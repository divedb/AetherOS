#include <aether/ktest/ktest.h>
#include <aether/ktest/suites.h>

#include <stdbool.h>
#include <stdint.h>

#include <aether/binfmts.h>
#include <aether/string.h>
#include <aether/slab.h>
#include <aether/mm.h>
#include <aether/pmm.h>
#include <aether/uaccess.h>
#include <asm/vmm.h>
#include <aether/elf.h>

extern const uint8_t hello_elf_start[];
extern const uint8_t hello_elf_end[];

void test_userspace_run(void)
{
    ktest_suite("userspace");

    /// \brief The embedded ELF must be non-empty.
    uint64_t size = (uint64_t)(hello_elf_end - hello_elf_start);
    KTEST_ASSERT(size > 0);

    /// \brief elf_load must succeed on the embedded hello binary.
    uint64_t pages_before = pmm_free_pages();
    elf_load_result_t r;
    bool ok = elf_load(hello_elf_start, size, &r);
    KTEST_ASSERT(ok);
    if (ok) {
        /// \brief Entry point must be in user address space.
        KTEST_ASSERT(r.entry < 0x800000000000ULL);
        /// \brief New address space must differ from kernel PML4.
        KTEST_ASSERT(r.cr3 != vmm_pml4_phys());
        KTEST_ASSERT(r.cr3 != 0);
        /// \brief elf_load must have consumed pages (segment data plus page
        /// tables; the stack is a lazy VMA and consumes nothing at load).
        KTEST_ASSERT(pmm_free_pages() < pages_before);
        /// \brief The reported page count is the eager segment seed: it must
        /// be positive and no larger than everything the load consumed (the
        /// difference is page-table pages).
        KTEST_ASSERT(r.pages > 0);
        KTEST_ASSERT(r.pages <= pages_before - pmm_free_pages());
        /// \brief mm_put must recover all allocated pages (data, page tables,
        /// and the address-space root).
        mm_put(r.mm);
        KTEST_ASSERT(pmm_free_pages() == pages_before);
    }

    /// \brief elf_load must reject a bad ELF magic.
    static const uint8_t bad[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    elf_load_result_t r2;
    bool ok2 = elf_load(bad, sizeof(bad), &r2);
    KTEST_ASSERT(!ok2);

    /// \brief A malformed ELF that fails *after* the address space is created must not
    /// leak it.  Every such path used to return without vmm_space_destroy, so a
    /// user could exhaust physical memory by spawning a bad binary in a loop.
    /// e_phoff past the image passes the early header checks and trips the
    /// bounds check inside the segment loop, i.e. after vmm_space_create.
    uint8_t *evil = (uint8_t *)kmalloc((uint32_t)size);
    KTEST_ASSERT(evil != NULL);
    if (evil) {
        memcpy(evil, hello_elf_start, size);
        struct elf64_ehdr *eh = (struct elf64_ehdr *)evil;
        eh->e_phoff = size + 0x1000ULL;      ///< \brief non-zero, but out of bounds

        uint64_t free_before = pmm_free_pages();
        elf_load_result_t r3;
        KTEST_ASSERT(elf_load(evil, size, &r3) == false);
        /// \brief The whole address space must have been handed back.
        KTEST_ASSERT(pmm_free_pages() == free_before);
        kfree(evil);
    }

    /// \brief copy_to/from_user fault recovery (Phase 3)

    /// \brief Above the user limit: rejected by the range check.
    char kbuf[8];
    KTEST_ASSERT(copy_from_user(kbuf, (const void *)0x900000000000ULL, 4) == false);
    KTEST_ASSERT(copy_to_user((void *)0x900000000000ULL, kbuf, 4) == false);

    /// \brief Map a real user-range page in the current address space and verify both
    /// directions succeed, then unmap and verify the access now faults and is
    /// recovered (returns false) instead of panicking the kernel.
    uint64_t uphys = pmm_alloc_page();
    KTEST_ASSERT(uphys != PMM_ALLOC_FAILED);
    if (uphys != PMM_ALLOC_FAILED) {
        const uint64_t uva = 0x555555000000ULL; ///< \brief high user range, unmapped
        KTEST_ASSERT(vmm_map(uva, uphys, VMM_WRITABLE | VMM_USER));
        uint8_t *dm = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + uphys);

        /// \brief copy_to_user writes the user page.
        KTEST_ASSERT(copy_to_user((void *)uva, "Hi", 3) == true);
        KTEST_ASSERT(dm[0] == 'H' && dm[1] == 'i' && dm[2] == '\0');

        /// \brief copy_from_user reads it back.
        char got[4] = {0};
        KTEST_ASSERT(copy_from_user(got, (const void *)uva, 3) == true);
        KTEST_ASSERT(got[0] == 'H' && got[1] == 'i' && got[2] == '\0');

        /// \brief strncpy_from_user honors the NUL terminator.
        char s[8] = {0};
        KTEST_ASSERT(strncpy_from_user(s, (const void *)uva, sizeof(s)) == 2);

        /// \brief After unmapping, the same access must fault and recover.
        KTEST_ASSERT(vmm_unmap(uva));
        KTEST_ASSERT(copy_from_user(got, (const void *)uva, 3) == false);
        KTEST_ASSERT(copy_to_user((void *)uva, "zz", 2) == false);

        pmm_free_page(uphys);
    }
}
