#ifndef AETHER_BOOT_LOADER_H
#define AETHER_BOOT_LOADER_H

#include <stddef.h>

#include "efi.h"
#include "os/bootinfo.h"
#include "os/elf64.h"

#define PAGE_PRESENT 0x001ULL
#define PAGE_WRITABLE 0x002ULL

/* Firmware services; only usable before ExitBootServices succeeds. */
void efi_puts(struct efi_system_table* st, const char* text);

void die(struct efi_system_table* st, const char* message);

void* alloc_low_pages(struct efi_system_table* st, uint64_t pages);

uint8_t* read_kernel_file(struct efi_system_table* st,
                          efi_handle_t image_handle, uint64_t* file_size);

void populate_framebuffer(struct efi_system_table* st,
                          struct os_boot_info* boot_info);

uint64_t find_rsdp(struct efi_system_table* st);

void get_final_memory_map_and_exit(struct efi_system_table* st,
                                   efi_handle_t image_handle,
                                   struct os_boot_info* boot_info);

/* ELF validation and loading into the initial address space. */
void validate_kernel_elf(struct efi_system_table* st,
                         const struct elf64_ehdr* ehdr, uint64_t file_size);

void load_kernel_segments(struct efi_system_table* st,
                          const uint8_t* kernel_file, uint64_t file_size,
                          const struct elf64_ehdr* ehdr,
                          struct os_boot_info* boot_info, uint64_t* pml4);

/* Initial x86-64 page tables and the final CR3 switch. */
uint64_t* alloc_page_table(struct efi_system_table* st);

void map_4k_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags);

void map_2m_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags);

void switch_page_table(uint64_t pml4_phys);

#endif
