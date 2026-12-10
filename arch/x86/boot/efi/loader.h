#ifndef AETHER_BOOT_LOADER_H
#define AETHER_BOOT_LOADER_H

#include <aether/elf.h>
#include <asm/bootinfo.h>
#include <stddef.h>

#include "efi.h"

#define PAGE_PRESENT 0x001ULL
#define PAGE_WRITABLE 0x002ULL

/// \brief Print text using the UEFI console before exiting boot services.
///
/// \param st UEFI system table.
/// \param text Null-terminated text to print.
/// \return No value.
void efi_puts(struct efi_system_table* st, const char* text);

/// \brief Print a fatal loader error and halt before exiting boot services.
///
/// \param st UEFI system table.
/// \param message Null-terminated error message.
/// \return Does not return.
void die(struct efi_system_table* st, const char* message);

/// \brief Allocate zeroed pages below the early direct-map limit.
///
/// \param st    UEFI system table with active boot services.
/// \param pages Number of 4 KiB pages to allocate.
/// \return      Pointer to the allocated pages; halts on allocation failure.
void* alloc_early_mapped_pages(struct efi_system_table* st, uint64_t pages);

/// \brief Read EFI\OS\KERNEL.ELF from the loader volume.
///
/// \param st UEFI system table with active boot services.
/// \param image_handle Handle of the running loader image.
/// \param file_size Receives the kernel file size in bytes.
/// \return Kernel file buffer; halts on failure.
uint8_t* read_kernel_file(struct efi_system_table* st,
                          efi_handle_t image_handle, uint64_t* file_size);

/// \brief Collect the current UEFI graphics framebuffer information.
///
/// \param st UEFI system table with active boot services.
/// \param boot_info Receives framebuffer information when available.
/// \return No value.
void populate_framebuffer(struct efi_system_table* st,
                          struct os_boot_info* boot_info);

/// \brief Find the ACPI RSDP in the UEFI configuration tables.
///
/// \param st UEFI system table.
/// \return RSDP address, or zero if none is found.
uint64_t find_rsdp(struct efi_system_table* st);

/// \brief Acquire the final memory map and exit UEFI boot services.
///
/// \param st UEFI system table with active boot services.
/// \param image_handle Handle of the running loader image.
/// \param boot_info Receives the final memory map and descriptor metadata.
/// \return No value; returns after ExitBootServices succeeds.
void get_final_memory_map_and_exit(struct efi_system_table* st,
                                   efi_handle_t image_handle,
                                   struct os_boot_info* boot_info);

/// \brief Validate the ELF header and program-header bounds.
///
/// \param st UEFI system table used to report fatal errors.
/// \param ehdr Kernel ELF header.
/// \param file_size Kernel file size in bytes.
/// \return No value; halts if validation fails.
void validate_kernel_elf(struct efi_system_table* st,
                         const struct elf64_ehdr* ehdr, uint64_t file_size);

/// \brief Load kernel segments and map them into the initial address space.
///
/// \param st UEFI system table with active boot services.
/// \param kernel_file Complete kernel ELF file buffer.
/// \param file_size Kernel file size in bytes.
/// \param ehdr Validated kernel ELF header.
/// \param boot_info Receives the loaded kernel address ranges.
/// \param pml4 Root of the initial page tables.
/// \return No value; halts on failure.
void load_kernel_segments(struct efi_system_table* st,
                          const uint8_t* kernel_file, uint64_t file_size,
                          const struct elf64_ehdr* ehdr,
                          struct os_boot_info* boot_info, uint64_t* pml4);

/// \brief Allocate a zeroed page table below the early direct-map limit.
///
/// \param st UEFI system table with active boot services.
/// \return   Pointer to the page table; halts on allocation failure.
uint64_t* alloc_page_table(struct efi_system_table* st);

/// \brief Map an address range using 4 KiB pages.
///
/// \param st UEFI system table with active boot services.
/// \param pml4 Root of the page tables to update.
/// \param virt Starting virtual address, aligned to the mapping page size.
/// \param phys Starting physical address, aligned to the mapping page size.
/// \param size Range size in bytes, rounded up to the mapping page size.
/// \param flags Page entry flags; the present bit is added automatically.
/// \return No value; halts if page-table allocation fails.
void map_4k_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags);

/// \brief Map an address range using 2 MiB pages.
///
/// \param st UEFI system table with active boot services.
/// \param pml4 Root of the page tables to update.
/// \param virt Starting virtual address, aligned to the mapping page size.
/// \param phys Starting physical address, aligned to the mapping page size.
/// \param size Range size in bytes, rounded up to the mapping page size.
/// \param flags Page entry flags; the present bit is added automatically.
/// \return No value; halts if page-table allocation fails.
void map_2m_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags);

/// \brief Activate the initial page tables by loading CR3.
///
/// \param pml4_phys Physical address of the PML4 table.
/// \return No value.
void switch_page_table(uint64_t pml4_phys);

#endif
