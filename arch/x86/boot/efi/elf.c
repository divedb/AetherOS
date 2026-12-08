#include "loader.h"
#include "util/math_util.h"
#include "util/mem_util.h"

void validate_kernel_elf(struct efi_system_table* st,
                         const struct elf64_ehdr* ehdr, uint64_t file_size) {
  if (file_size < sizeof(*ehdr)) {
    die(st, "kernel ELF is too small");
  }
  if (ehdr->e_ident[0] != ELFMAG0 || ehdr->e_ident[1] != ELFMAG1 ||
      ehdr->e_ident[2] != ELFMAG2 || ehdr->e_ident[3] != ELFMAG3) {
    die(st, "kernel file is not ELF");
  }
  if (ehdr->e_ident[4] != ELFCLASS64 || ehdr->e_ident[5] != ELFDATA2LSB ||
      ehdr->e_ident[6] != EV_CURRENT) {
    die(st, "kernel ELF class/data/version invalid");
  }
  if (ehdr->e_type != ET_EXEC || ehdr->e_machine != EM_X86_64 ||
      ehdr->e_version != EV_CURRENT) {
    die(st, "kernel ELF target invalid");
  }
  if (ehdr->e_phentsize != sizeof(struct elf64_phdr) || ehdr->e_phnum == 0) {
    die(st, "kernel ELF program headers invalid");
  }
  uint64_t ph_end =
      ehdr->e_phoff + (uint64_t)ehdr->e_phnum * sizeof(struct elf64_phdr);
  if (ehdr->e_phoff >= file_size || ph_end > file_size) {
    die(st, "kernel ELF program headers out of range");
  }
  if (ehdr->e_entry < OS_KERNEL_VMA_BASE) {
    die(st, "kernel entry is not higher-half");
  }
}

void load_kernel_segments(struct efi_system_table* st,
                          const uint8_t* kernel_file, uint64_t file_size,
                          const struct elf64_ehdr* ehdr,
                          struct os_boot_info* boot_info, uint64_t* pml4) {
  const struct elf64_phdr* phdrs =
      (const struct elf64_phdr*)(kernel_file + ehdr->e_phoff);
  uint64_t phys_start = UINT64_MAX;
  uint64_t phys_end = 0;
  uint64_t virt_start = UINT64_MAX;
  uint64_t virt_end = 0;

  for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
    const struct elf64_phdr* ph = &phdrs[i];
    if (ph->p_type != PT_LOAD) {
      continue;
    }
    if (ph->p_memsz < ph->p_filesz || ph->p_offset + ph->p_filesz > file_size) {
      die(st, "kernel PT_LOAD range invalid");
    }
    if (ph->p_vaddr < OS_KERNEL_VMA_BASE || ph->p_paddr == 0) {
      die(st, "kernel PT_LOAD address invalid");
    }

    uint64_t load_start = align_down(ph->p_paddr, OS_PAGE_SIZE);
    uint64_t load_end = align_up(ph->p_paddr + ph->p_memsz, OS_PAGE_SIZE);
    efi_physical_address_t alloc_addr = load_start;
    efi_uintn_t page_count = (load_end - load_start) / OS_PAGE_SIZE;
    efi_status_t status = st->boot_services->allocate_pages(
        EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, page_count, &alloc_addr);
    if (EFI_ERROR(status)) {
      die(st, "cannot allocate kernel segment at requested paddr");
    }

    mem_set((void*)(uintptr_t)load_start, 0, load_end - load_start);
    mem_copy((void*)(uintptr_t)ph->p_paddr, kernel_file + ph->p_offset,
             ph->p_filesz);

    uint64_t map_flags = PAGE_PRESENT;
    if ((ph->p_flags & PF_W) != 0) {
      map_flags |= PAGE_WRITABLE;
    }
    map_4k_range(st, pml4, ph->p_vaddr, ph->p_paddr, ph->p_memsz, map_flags);

    if (load_start < phys_start) {
      phys_start = load_start;
    }
    if (load_end > phys_end) {
      phys_end = load_end;
    }
    if (ph->p_vaddr < virt_start) {
      virt_start = ph->p_vaddr;
    }
    if (ph->p_vaddr + ph->p_memsz > virt_end) {
      virt_end = ph->p_vaddr + ph->p_memsz;
    }
  }

  if (phys_start == UINT64_MAX) {
    die(st, "kernel ELF contains no loadable segments");
  }

  boot_info->kernel_phys_start = phys_start;
  boot_info->kernel_phys_end = phys_end;
  boot_info->kernel_virt_start = virt_start;
  boot_info->kernel_virt_end = align_up(virt_end, OS_PAGE_SIZE);
}
