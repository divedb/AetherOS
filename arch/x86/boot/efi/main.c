#include "loader.h"

__attribute__((used, section(".reloc"),
               aligned(4))) static const uint32_t pe_reloc_directory[] = {
    0,
    8,
};

typedef void (*kernel_entry_t)(const struct os_boot_info* boot_info);

efi_status_t EFIAPI efi_main(efi_handle_t image_handle,
                             struct efi_system_table* system_table) {
  struct efi_system_table* st = system_table;
  (void)st->boot_services->set_watchdog_timer(0, 0, 0, NULL);
  efi_puts(st, "OS loader: starting\n");

  uint64_t kernel_file_size = 0;
  uint8_t* kernel_buffer =
      read_kernel_file(st, image_handle, &kernel_file_size);

  const struct elf64_ehdr* ehdr = (const struct elf64_ehdr*)kernel_buffer;
  validate_kernel_elf(st, ehdr, kernel_file_size);

  struct os_boot_info* boot_info = alloc_early_mapped_pages(st, 1);
  boot_info->magic = OS_BOOTINFO_MAGIC;
  boot_info->version = OS_BOOTINFO_VERSION;
  boot_info->size = sizeof(*boot_info);
  boot_info->direct_map_base = OS_DIRECT_MAP_BASE;
  boot_info->direct_map_size = OS_EARLY_DIRECT_MAP_SIZE;
  boot_info->rsdp = find_rsdp(st);
  populate_framebuffer(st, boot_info);

  uint64_t* pml4 = alloc_page_table(st);
  map_2m_range(st, pml4, 0, 0, OS_EARLY_DIRECT_MAP_SIZE, PAGE_WRITABLE);
  map_2m_range(st, pml4, OS_DIRECT_MAP_BASE, 0, OS_EARLY_DIRECT_MAP_SIZE,
               PAGE_WRITABLE);

  load_kernel_segments(st, kernel_buffer, kernel_file_size, ehdr, boot_info,
                       pml4);
  boot_info->page_table_root = (uint64_t)(uintptr_t)pml4;

  efi_puts(st, "OS loader: exiting boot services\n");
  get_final_memory_map_and_exit(st, image_handle, boot_info);
  switch_page_table((uint64_t)(uintptr_t)pml4);

  kernel_entry_t entry = (kernel_entry_t)(uintptr_t)ehdr->e_entry;
  entry(boot_info);

  for (;;) {
    __asm__ volatile("hlt");
  }
}
