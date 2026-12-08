#include <aether/binfmts.h>

#include <stdbool.h>
#include <stdint.h>

#include <aether/serial.h>
#include <aether/pagemap.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/mm.h>
#include <aether/pmm.h>
#include <asm/vmm.h>
#include <aether/elf.h>
#include <aether/align.h>

#define PAGE_SIZE 4096ULL
#define USER_STACK_PAGES 4ULL
#define USER_STACK_TOP   0x800000000000ULL   ///< \brief exclusive: first byte above stack
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)

/// \brief Ceiling on the pages one image may map (64 MiB).  p_memsz is attacker-chosen
/// and bounded only by the user address range, so without this a single crafted
/// header drives the mapping loop until the PMM is empty -- a whole-machine
/// memory DoS from an unprivileged spawn, well before the failure path unwinds.
/// Far above anything this system's programs need; the user heap is a 256 KiB
/// static arena.
#define ELF_MAX_PAGES    16384ULL

static uint64_t div_ceil(uint64_t n, uint64_t d)
{
    return (n + d - 1U) / d;
}

bool elf_load(const void *image, uint64_t size, elf_load_result_t *out)
{
    if (image == NULL || size < sizeof(struct elf64_ehdr)) {
        serial_write("elf: image too small\n");
        return false;
    }

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)image;

    /// \brief Validate ELF magic and class.
    if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
        eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3) {
        serial_write("elf: bad magic\n");
        return false;
    }
    if (eh->e_ident[4] != ELFCLASS64) {
        serial_write("elf: not ELF64\n");
        return false;
    }
    if (eh->e_type != ET_EXEC) {
        serial_write("elf: not ET_EXEC\n");
        return false;
    }
    if (eh->e_machine != EM_X86_64) {
        serial_write("elf: not x86-64\n");
        return false;
    }
    if (eh->e_phoff == 0 || eh->e_phnum == 0) {
        serial_write("elf: no program headers\n");
        return false;
    }
    /// \brief A zero (or undersized) e_phentsize makes phdr_off constant, so the same
    /// PT_LOAD is processed e_phnum times -- and vmm_space_map overwrites an
    /// existing PTE without freeing the page under it, so each repeat leaks a
    /// page that vmm_space_destroy will never see.
    if (eh->e_phentsize < sizeof(struct elf64_phdr)) {
        serial_write("elf: bad e_phentsize\n");
        return false;
    }

    /// \brief Create a fresh VMA-driven address space.
    struct mm *mm = mm_alloc();
    if (mm == NULL) {
        serial_write("elf: mm_alloc failed\n");
        return false;
    }

    /// \brief Load each PT_LOAD segment.
    uint64_t total_pages = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        uint64_t phdr_off = eh->e_phoff + (uint64_t)i * eh->e_phentsize;
        /// \brief Overflow-safe bounds check: reject if the addition wrapped past
        /// 2^64 or the header would extend past the loaded image.
        if (phdr_off < eh->e_phoff || phdr_off > size ||
            size - phdr_off < sizeof(struct elf64_phdr)) {
            serial_write("elf: phdr out of bounds\n");
            goto fail;
        }
        const struct elf64_phdr *ph =
            (const struct elf64_phdr *)((const uint8_t *)image + phdr_off);

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        /// \brief Overflow-safe bounds check on the segment's on-image file data.
        if (ph->p_offset > size || size - ph->p_offset < ph->p_filesz) {
            serial_write("elf: segment file data out of bounds\n");
            goto fail;
        }

        uint32_t vma_flags = VM_ANON;
        if (ph->p_flags & PF_W) {
            vma_flags |= VM_WRITE;
        }
        /// \brief Honour the segment's execute bit instead of mapping everything RWX,
        /// so a write into a data segment cannot be turned into code.
        if (ph->p_flags & PF_X) {
            vma_flags |= VM_EXEC;
        }

        uint64_t vbase  = align_down(ph->p_vaddr, PAGE_SIZE);
        uint64_t vend   = ph->p_vaddr + ph->p_memsz;
        /// \brief Confine the segment to the user address range.  A crafted ELF could
        /// otherwise request a kernel-half p_vaddr; vmm_space_map walks the
        /// kernel page tables (shared across every address space), so such a
        /// mapping would corrupt global kernel memory and grant userspace
        /// access to it.  Also rejects the p_vaddr + p_memsz overflow case.
        if (vend < ph->p_vaddr || ph->p_vaddr >= USER_STACK_TOP ||
            vend > USER_STACK_TOP) {
            serial_write("elf: segment vaddr out of user range\n");
            goto fail;
        }
        uint64_t npages = div_ceil(vend - vbase, PAGE_SIZE);
        total_pages += npages;
        if (total_pages > ELF_MAX_PAGES) {
            serial_write("elf: image wants too many pages\n");
            goto fail;
        }

        const uint8_t *src = (const uint8_t *)image + ph->p_offset;
        uint64_t bytes_left = ph->p_filesz;

        for (uint64_t p = 0; p < npages; ++p) {
            uint64_t phys = pmm_alloc_page();
            if (phys == PMM_ALLOC_FAILED) {
                serial_write("elf: pmm_alloc_page failed\n");
                goto fail;
            }

            uint8_t *page_virt = (uint8_t *)(uintptr_t)
                (vmm_direct_map_base() + phys);
            memset(page_virt, 0, PAGE_SIZE);

            uint64_t virt_page = vbase + p * PAGE_SIZE;
            uint64_t page_off  = (p == 0) ? (ph->p_vaddr - vbase) : 0ULL;
            uint64_t copy_len  = (bytes_left > PAGE_SIZE - page_off)
                                     ? (PAGE_SIZE - page_off)
                                     : bytes_left;
            if (copy_len > 0) {
                memcpy(page_virt + page_off, src, copy_len);
                src        += copy_len;
                bytes_left -= copy_len;
            }

            if (!mm_map_page(mm, virt_page, phys, vma_flags)) {
                serial_write("elf: mm_map_page failed\n");
                goto fail;
            }
        }

        /// \brief The VMA records the policy for the pages just mapped; an
        /// adjacent segment with identical flags merges into this one.
        if (!mm_add_vma(mm, vbase, vend - vbase, vma_flags)) {
            serial_write("elf: vma add failed\n");
            goto fail;
        }
    }

    /// \brief The stack is a lazy grow-down VMA (Phase 4): nothing is mapped
    /// at spawn; the first touch faults in a zeroed page, and mm_fault
    /// extends the VMA downward (bounded by MM_STACK_MAX) as the stack
    /// grows.  The initial 16 KiB covers the entry frame's first push.
    if (!mm_add_vma(mm, USER_STACK_BASE, USER_STACK_PAGES * PAGE_SIZE,
            VM_ANON | VM_READ | VM_WRITE | VM_GROWSDOWN)) {
        serial_write("elf: stack vma add failed\n");
        goto fail;
    }

    /// \brief The program break starts one page past the highest segment, so
    /// sys_brk can grow a private heap without colliding with anything.
    uint64_t image_top = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            ((const uint8_t *)image + eh->e_phoff +
             (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_vaddr + ph->p_memsz > image_top) {
            image_top = ph->p_vaddr + ph->p_memsz;
        }
    }
    mm_set_brk_base(mm, image_top);

    out->entry   = eh->e_entry;
    out->user_sp = USER_STACK_TOP - 16ULL;  ///< \brief 16-byte aligned below top
    out->cr3     = mm->pgd;
    out->mm      = mm;
    /// \brief Eagerly mapped pages only (segments): the stack is a lazy VMA
    /// and brk starts empty, so the resident seed excludes them.
    out->pages   = total_pages;
    return true;

fail:
    /// \brief Every failure past mm_alloc must release the whole address space,
    /// or the PML4, its page tables and every segment page mapped so far leak.
    /// These paths are all reachable from a user-supplied ELF via sys_spawn, so
    /// leaking here lets an unprivileged loop exhaust physical memory.
    mm_put(mm);
    return false;
}

/* ---- Demand-paged exec (Phase 5) -------------------------------------- */

/// \brief Header+phdr read budget: the only I/O a demand-paged exec does.
#define ELF_PHDR_MAX 64U
#define ELF_HDR_BUF  (sizeof(struct elf64_ehdr) + ELF_PHDR_MAX * sizeof(struct elf64_phdr))

bool elf_load_node(vfs_node_t *node, elf_load_result_t *out)
{
    if (node == NULL || node->mapping == NULL || node->mapping->a_ops == NULL) {
        serial_write("elf: node has no page-cache mapping\n");
        return false;
    }
    if (node->size < sizeof(struct elf64_ehdr)) {
        serial_write("elf: image too small\n");
        return false;
    }

    /// \brief Read the ELF header and program headers through the page cache —
    /// spawn touches nothing else; segment pages fault in on execution.
    uint8_t hdr[ELF_HDR_BUF];
    {
        uint64_t want = sizeof(struct elf64_ehdr);
        vfs_fs_lock();
        int64_t n = filecache_read(node, 0, hdr, (uint32_t)want);
        if (n != (int64_t)want) {
            vfs_fs_unlock();
            serial_write("elf: header read failed\n");
            return false;
        }
        const struct elf64_ehdr *eh = (const struct elf64_ehdr *)hdr;
        if (eh->e_phoff == 0 || eh->e_phnum == 0 ||
            eh->e_phnum > ELF_PHDR_MAX ||
            eh->e_phentsize != sizeof(struct elf64_phdr)) {
            vfs_fs_unlock();
            serial_write("elf: bad program headers\n");
            return false;
        }
        /// \brief A zero (or undersized) e_phentsize would make phdr_off
        /// constant and the same PT_LOAD would be processed e_phnum times;
        /// see the in-memory loader's comment for the leak that caused.
        uint64_t phsz = (uint64_t)eh->e_phnum * eh->e_phentsize;
        if (eh->e_phoff >= node->size || phsz > node->size - eh->e_phoff) {
            vfs_fs_unlock();
            serial_write("elf: phdrs out of bounds\n");
            return false;
        }
        int64_t pn = filecache_read(node, eh->e_phoff,
            hdr + sizeof(struct elf64_ehdr), (uint32_t)phsz);
        vfs_fs_unlock();
        if (pn != (int64_t)phsz) {
            serial_write("elf: phdr read failed\n");
            return false;
        }
    }

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)hdr;

    if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
        eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3) {
        serial_write("elf: bad magic\n");
        return false;
    }
    if (eh->e_ident[4] != ELFCLASS64 || eh->e_type != ET_EXEC ||
        eh->e_machine != EM_X86_64) {
        serial_write("elf: wrong class/type/machine\n");
        return false;
    }

    struct mm *mm = mm_alloc();
    if (mm == NULL) {
        serial_write("elf: mm_alloc failed\n");
        return false;
    }

    uint64_t image_top = 0;
    for (uint16_t i = 0; i < eh->e_phnum; ++i) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            (hdr + sizeof(struct elf64_ehdr) + (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }

        uint32_t vflags = VM_READ;
        if (ph->p_flags & PF_W) vflags |= VM_WRITE;
        if (ph->p_flags & PF_X) vflags |= VM_EXEC;

        uint64_t vbase = align_down(ph->p_vaddr, PAGE_SIZE);
        uint64_t vend  = ph->p_vaddr + ph->p_memsz;
        if (vend < ph->p_vaddr || ph->p_vaddr >= USER_STACK_TOP ||
            vend > USER_STACK_TOP) {
            serial_write("elf: segment vaddr out of user range\n");
            goto fail;
        }
        /// \brief The file offset covering vbase.  ELF requires
        /// p_offset ≡ p_vaddr (mod page); enforce it so pgoff is exact.
        uint64_t fbase = ph->p_offset - (ph->p_vaddr - vbase);
        if (ph->p_offset < ph->p_vaddr - vbase ||
            (fbase & (PAGE_SIZE - 1)) != 0) {
            serial_write("elf: segment offset misaligned\n");
            goto fail;
        }

        /// \brief Only p_filesz comes from the file.  The rest of the last
        /// file page and every page after it are bss and must read as zero,
        /// as in Linux's load_elf_binary (padzero + an anonymous mapping).
        if (ph->p_filesz > ph->p_memsz) {
            serial_write("elf: segment filesz exceeds memsz\n");
            goto fail;
        }
        uint64_t fend = ph->p_vaddr + ph->p_filesz;
        uint64_t anon_start = vbase;
        if (ph->p_filesz != 0) {
            if (!mm_map_file_range(mm, vbase, fend - vbase, vflags, node,
                    fbase >> 12)) {
                serial_write("elf: segment vma failed\n");
                goto fail;
            }
            anon_start = align_up(fend, PAGE_SIZE);
        }
        uint64_t anon_end = align_up(vend, PAGE_SIZE);
        if (anon_end > anon_start &&
            !mm_map_anon_range(mm, anon_start, anon_end - anon_start,
                vflags)) {
            serial_write("elf: bss vma failed\n");
            goto fail;
        }
        uint64_t tail = fend & (PAGE_SIZE - 1);
        if (ph->p_filesz != 0 && ph->p_memsz > ph->p_filesz && tail != 0) {
            /// \brief The page holding the end of the file bytes is shared
            /// with bss: take a private copy now and clear its tail.
            uint64_t pte = 0;
            if ((vflags & VM_WRITE) == 0 || !mm_fault(mm, fend, 2, 0) ||
                !vmm_space_pte_peek(mm->pgd, fend, &pte) ||
                (pte & 0x1ULL) == 0) {
                serial_write("elf: bss tail page failed\n");
                goto fail;
            }
            uint8_t *page = (uint8_t *)(uintptr_t)(vmm_direct_map_base() +
                (pte & 0x000ffffffffff000ULL));
            memset(page + tail, 0, PAGE_SIZE - tail);
        }
        if (vend > image_top) {
            image_top = vend;
        }
    }
    if (image_top == 0) {
        serial_write("elf: no loadable segments\n");
        goto fail;
    }

    /// \brief The stack is a lazy grow-down VMA, exactly like the in-memory
    /// loader's Phase 4 shape.
    if (!mm_add_vma(mm, USER_STACK_BASE, USER_STACK_PAGES * PAGE_SIZE,
            VM_ANON | VM_READ | VM_WRITE | VM_GROWSDOWN)) {
        serial_write("elf: stack vma add failed\n");
        goto fail;
    }

    mm_set_brk_base(mm, image_top);

    out->entry   = eh->e_entry;
    out->user_sp = USER_STACK_TOP - 16ULL;
    out->cr3     = mm->pgd;
    out->mm      = mm;
    out->pages   = 0;   /* nothing eager: every page faults in on demand */
    return true;

fail:
    mm_put(mm);
    return false;
}
