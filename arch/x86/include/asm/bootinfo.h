#ifndef _ASM_X86_BOOTINFO_H
#define _ASM_X86_BOOTINFO_H

#include <stdint.h>

#define OS_BOOTINFO_MAGIC 0x4f53424f4f54494eULL
#define OS_BOOTINFO_VERSION 1U

#define OS_KERNEL_VMA_BASE 0xffffffff80000000ULL
#define OS_KERNEL_LMA_BASE 0x0000000000200000ULL
#define OS_DIRECT_MAP_BASE 0xffff800000000000ULL
#define OS_EARLY_DIRECT_MAP_SIZE (64ULL * 1024ULL * 1024ULL * 1024ULL)

#define OS_PAGE_SIZE 4096ULL

enum os_framebuffer_format {
  OS_FB_FORMAT_RGB = 0,
  OS_FB_FORMAT_BGR = 1,
  OS_FB_FORMAT_BITMASK = 2,
  OS_FB_FORMAT_UNKNOWN = 0xffffffffU,
};

struct os_framebuffer_info {
  uint64_t base;
  uint32_t width;
  uint32_t height;
  uint32_t pixels_per_scanline;
  uint32_t format;
  uint32_t red_mask;
  uint32_t green_mask;
  uint32_t blue_mask;
  uint32_t reserved_mask;
};

/// \brief Boot information passed from the bootloader to the kernel. The kernel
///        should not modify this structure, and it is only valid during early
///        boot.
struct os_boot_info {
  /// Magic number to identify the structure. Should be OS_BOOTINFO_MAGIC.
  uint64_t magic;

  /// Version of the boot information structure. Should be OS_BOOTINFO_VERSION.
  uint32_t version;

  /// Size of the structure in bytes. Should be sizeof(struct os_boot_info).
  uint32_t size;

  /// Flags indicating various boot options and features. The meaning of the
  /// flags is defined by the bootloader and may vary between implementations.
  uint64_t flags;

  /// Physical address of the RSDP (Root System Description Pointer) for ACPI.
  uint64_t rsdp;

  /// Physical address of the memory map provided by the bootloader. The memory
  /// map describes the available and reserved memory regions in the system.
  uint64_t memory_map;

  /// Size of the memory map in bytes. This indicates how much memory is
  /// described by the memory map.
  uint64_t memory_map_size;

  /// Version of the memory map structure. The meaning of the version is defined
  /// by the bootloader and may vary between implementations.
  uint64_t memory_descriptor_size;

  /// Number of entries in the memory map. This indicates how many memory
  /// regions are described by the memory map.
  uint32_t memory_descriptor_version;

  /// Reserved for future use. Should be set to 0.
  uint32_t reserved0;

  /// Physical address of the framebuffer provided by the bootloader. The
  /// framebuffer is used for graphical output during early boot.
  struct os_framebuffer_info framebuffer;

  /// Physical address of the kernel's start and end in physical memory. These
  /// values are used to determine the kernel's memory footprint and for memory
  /// management purposes.
  uint64_t kernel_phys_start;

  /// Physical address of the kernel's end in physical memory. This value is
  /// used to determine the kernel's memory footprint and for memory management
  /// purposes.
  uint64_t kernel_phys_end;

  /// Virtual address of the kernel's start and end in virtual memory. These
  /// values are used to determine the kernel's virtual memory layout and for
  /// memory management purposes.
  uint64_t kernel_virt_start;

  /// Virtual address of the kernel's end in virtual memory. This value is used
  /// to determine the kernel's virtual memory layout and for memory management
  /// purposes.
  uint64_t kernel_virt_end;

  /// Physical address of the kernel's page table root. This value is used to
  /// set up the kernel's virtual memory mapping and for memory management
  /// purposes.
  uint64_t direct_map_base;

  /// Size of the direct map region in bytes. This value is used to determine
  /// the size of the direct map region and for memory management purposes.
  uint64_t direct_map_size;

  /// Physical address of the kernel's page table root. This value is used to
  /// set up the kernel's virtual memory mapping and for memory management
  /// purposes.
  uint64_t page_table_root;
};

struct os_uefi_memory_descriptor {
  uint32_t type;
  uint32_t pad;
  uint64_t physical_start;
  uint64_t virtual_start;
  uint64_t number_of_pages;
  uint64_t attribute;
};

enum os_uefi_memory_type {
  OS_EFI_RESERVED_MEMORY_TYPE = 0,
  OS_EFI_LOADER_CODE = 1,
  OS_EFI_LOADER_DATA = 2,
  OS_EFI_BOOT_SERVICES_CODE = 3,
  OS_EFI_BOOT_SERVICES_DATA = 4,
  OS_EFI_RUNTIME_SERVICES_CODE = 5,
  OS_EFI_RUNTIME_SERVICES_DATA = 6,
  OS_EFI_CONVENTIONAL_MEMORY = 7,
  OS_EFI_UNUSABLE_MEMORY = 8,
  OS_EFI_ACPI_RECLAIM_MEMORY = 9,
  OS_EFI_ACPI_MEMORY_NVS = 10,
  OS_EFI_MEMORY_MAPPED_IO = 11,
  OS_EFI_MEMORY_MAPPED_IO_PORT_SPACE = 12,
  OS_EFI_PAL_CODE = 13,
  OS_EFI_PERSISTENT_MEMORY = 14,
};

#endif
