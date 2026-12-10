#include <aether/align.h>
#include <stdbool.h>

#include "loader.h"
#include "string.h"

static const struct efi_guid loaded_image_protocol_guid = {
    0x5b1b31a1,
    0x9562,
    0x11d2,
    {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b},
};

static const struct efi_guid simple_file_system_protocol_guid = {
    0x0964e5b22,
    0x6459,
    0x11d2,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b},
};

static const struct efi_guid file_info_guid = {
    0x09576e92,
    0x6d3f,
    0x11d2,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b},
};

static const struct efi_guid graphics_output_protocol_guid = {
    0x9042a9de,
    0x23dc,
    0x4a38,
    {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a},
};

static const struct efi_guid acpi_20_table_guid = {
    0x8868e871,
    0xe4f1,
    0x11d3,
    {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81},
};

static const struct efi_guid acpi_10_table_guid = {
    0xeb9d2d30,
    0x2d88,
    0x11d3,
    {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d},
};

static const efi_char16_t kernel_path[] = {
    '\\', 'E', 'F', 'I', '\\', 'O', 'S', '\\', 'K', 'E',
    'R',  'N', 'E', 'L', '.',  'E', 'L', 'F',  0,
};

static bool guid_equal(const struct efi_guid* a, const struct efi_guid* b) {
  if (a->data1 != b->data1 || a->data2 != b->data2 || a->data3 != b->data3) {
    return false;
  }
  for (uint64_t i = 0; i < sizeof(a->data4); ++i) {
    if (a->data4[i] != b->data4[i]) {
      return false;
    }
  }
  return true;
}

void efi_puts(struct efi_system_table* st, const char* text) {
  efi_char16_t buffer[128];
  efi_uintn_t used = 0;

  while (*text != '\0') {
    if (*text == '\n') {
      buffer[used++] = '\r';
      if (used == (sizeof(buffer) / sizeof(buffer[0])) - 1U) {
        buffer[used] = 0;
        (void)st->con_out->output_string(st->con_out, buffer);
        used = 0;
      }
    }

    buffer[used++] = (efi_char16_t)(uint8_t)*text++;
    if (used == (sizeof(buffer) / sizeof(buffer[0])) - 1U) {
      buffer[used] = 0;
      (void)st->con_out->output_string(st->con_out, buffer);
      used = 0;
    }
  }

  if (used != 0) {
    buffer[used] = 0;
    (void)st->con_out->output_string(st->con_out, buffer);
  }
}

void die(struct efi_system_table* st, const char* message) {
  efi_puts(st, "OS loader fatal: ");
  efi_puts(st, message);
  efi_puts(st, "\n");

  for (;;) {
    __asm__ volatile("hlt");
  }
}

void* alloc_early_mapped_pages(struct efi_system_table* st, uint64_t pages) {
  efi_physical_address_t address = OS_EARLY_DIRECT_MAP_SIZE - OS_PAGE_SIZE;
  efi_status_t status = st->boot_services->allocate_pages(
      EFI_ALLOCATE_MAX_ADDRESS, EFI_LOADER_DATA, pages, &address);

  if (EFI_ERROR(status)) {
    die(st, "AllocatePages below early direct-map limit failed");
  }

  mem_set((void*)(uintptr_t)address, 0, pages * OS_PAGE_SIZE);

  return (void*)(uintptr_t)address;
}

static struct efi_file_protocol* open_kernel_file(struct efi_system_table* st,
                                                  efi_handle_t image_handle) {
  struct efi_loaded_image_protocol* loaded_image = NULL;
  struct efi_simple_file_system_protocol* file_system = NULL;
  struct efi_file_protocol* root = NULL;
  struct efi_file_protocol* kernel = NULL;

  efi_status_t status = st->boot_services->handle_protocol(
      image_handle, &loaded_image_protocol_guid, (void**)&loaded_image);

  if (EFI_ERROR(status)) {
    die(st, "LoadedImage protocol unavailable");
  }

  status = st->boot_services->handle_protocol(loaded_image->device_handle,
                                              &simple_file_system_protocol_guid,
                                              (void**)&file_system);
  if (EFI_ERROR(status)) {
    die(st, "SimpleFileSystem protocol unavailable");
  }

  status = file_system->open_volume(file_system, &root);

  if (EFI_ERROR(status)) {
    die(st, "cannot open EFI volume");
  }

  status = root->open(root, &kernel, kernel_path, EFI_FILE_MODE_READ, 0);

  if (EFI_ERROR(status)) {
    die(st, "cannot open EFI\\OS\\KERNEL.ELF");
  }

  (void)root->close(root);

  return kernel;
}

static void* read_entire_kernel_file(struct efi_system_table* st,
                                     struct efi_file_protocol* kernel_file,
                                     uint64_t* file_size) {
  efi_uintn_t info_size = 512;
  struct efi_file_info* info = NULL;
  efi_status_t status = st->boot_services->allocate_pool(
      EFI_LOADER_DATA, info_size, (void**)&info);
  if (EFI_ERROR(status)) {
    die(st, "cannot allocate file info buffer");
  }

  status =
      kernel_file->get_info(kernel_file, &file_info_guid, &info_size, info);
  if (status == EFI_BUFFER_TOO_SMALL) {
    (void)st->boot_services->free_pool(info);
    status = st->boot_services->allocate_pool(EFI_LOADER_DATA, info_size,
                                              (void**)&info);
    if (EFI_ERROR(status)) {
      die(st, "cannot allocate resized file info buffer");
    }
    status =
        kernel_file->get_info(kernel_file, &file_info_guid, &info_size, info);
  }
  if (EFI_ERROR(status)) {
    die(st, "cannot stat kernel ELF");
  }

  *file_size = info->file_size;
  void* buffer = NULL;
  status = st->boot_services->allocate_pool(EFI_LOADER_DATA,
                                            (efi_uintn_t)*file_size, &buffer);
  if (EFI_ERROR(status)) {
    die(st, "cannot allocate kernel file buffer");
  }

  status = kernel_file->set_position(kernel_file, 0);
  if (EFI_ERROR(status)) {
    die(st, "cannot seek kernel ELF");
  }

  efi_uintn_t read_size = (efi_uintn_t)*file_size;
  status = kernel_file->read(kernel_file, &read_size, buffer);
  if (EFI_ERROR(status) || read_size != (efi_uintn_t)*file_size) {
    die(st, "cannot read complete kernel ELF");
  }

  (void)st->boot_services->free_pool(info);
  return buffer;
}

void populate_framebuffer(struct efi_system_table* st,
                          struct os_boot_info* boot_info) {
  struct efi_graphics_output_protocol* gop = NULL;
  efi_status_t status = st->boot_services->locate_protocol(
      &graphics_output_protocol_guid, NULL, (void**)&gop);
  if (EFI_ERROR(status) || gop == NULL || gop->mode == NULL ||
      gop->mode->info == NULL) {
    return;
  }

  const struct efi_graphics_output_mode_information* info = gop->mode->info;
  boot_info->framebuffer.base = gop->mode->frame_buffer_base;
  boot_info->framebuffer.width = info->horizontal_resolution;
  boot_info->framebuffer.height = info->vertical_resolution;
  boot_info->framebuffer.pixels_per_scanline = info->pixels_per_scan_line;
  boot_info->framebuffer.red_mask = info->pixel_information.red_mask;
  boot_info->framebuffer.green_mask = info->pixel_information.green_mask;
  boot_info->framebuffer.blue_mask = info->pixel_information.blue_mask;
  boot_info->framebuffer.reserved_mask = info->pixel_information.reserved_mask;

  switch (info->pixel_format) {
    case 0:
      boot_info->framebuffer.format = OS_FB_FORMAT_RGB;
      break;
    case 1:
      boot_info->framebuffer.format = OS_FB_FORMAT_BGR;
      break;
    case 2:
      boot_info->framebuffer.format = OS_FB_FORMAT_BITMASK;
      break;
    default:
      boot_info->framebuffer.format = OS_FB_FORMAT_UNKNOWN;
      break;
  }
}

uint64_t find_rsdp(struct efi_system_table* st) {
  for (efi_uintn_t i = 0; i < st->number_of_table_entries; ++i) {
    const struct efi_configuration_table* table = &st->configuration_table[i];
    if (guid_equal(&table->vendor_guid, &acpi_20_table_guid) ||
        guid_equal(&table->vendor_guid, &acpi_10_table_guid)) {
      return (uint64_t)(uintptr_t)table->vendor_table;
    }
  }
  return 0;
}

/// \brief Acquire the final memory map and exit UEFI boot services.
///        Keep map acquisition and ExitBootServices together: allocating or
///        freeing memory between them can invalidate the map key.
///
/// \param st           UEFI system table; boot services must still be active.
/// \param image_handle Handle of the running loader image.
/// \param boot_info    Receives the final memory map and descriptor metadata.
void get_final_memory_map_and_exit(struct efi_system_table* st,
                                   efi_handle_t image_handle,
                                   struct os_boot_info* boot_info) {
  efi_uintn_t map_size = 0;
  efi_uintn_t map_key = 0;
  efi_uintn_t descriptor_size = 0;
  uint32_t descriptor_version = 0;
  efi_status_t status = st->boot_services->get_memory_map(
      &map_size, NULL, &map_key, &descriptor_size, &descriptor_version);

  if (status != EFI_BUFFER_TOO_SMALL || descriptor_size == 0) {
    die(st, "cannot size UEFI memory map");
  }

  map_size += descriptor_size * 32U;
  void* memory_map = alloc_early_mapped_pages(
      st, align_up(map_size, OS_PAGE_SIZE) / OS_PAGE_SIZE);

  for (;;) {
    efi_uintn_t current_size = map_size;
    status = st->boot_services->get_memory_map(&current_size, memory_map,
                                               &map_key, &descriptor_size,
                                               &descriptor_version);
    if (status == EFI_BUFFER_TOO_SMALL) {
      map_size += descriptor_size * 32U;
      memory_map = alloc_early_mapped_pages(
          st, align_up(map_size, OS_PAGE_SIZE) / OS_PAGE_SIZE);
      continue;
    }

    if (EFI_ERROR(status)) {
      die(st, "cannot read UEFI memory map");
    }

    boot_info->memory_map = (uint64_t)(uintptr_t)memory_map;
    boot_info->memory_map_size = current_size;
    boot_info->memory_descriptor_size = descriptor_size;
    boot_info->memory_descriptor_version = descriptor_version;

    status = st->boot_services->exit_boot_services(image_handle, map_key);

    if (status == EFI_SUCCESS) {
      return;
    }

    if (EFI_ERROR(status)) {
      continue;
    }
  }
}

uint8_t* read_kernel_file(struct efi_system_table* st,
                          efi_handle_t image_handle, uint64_t* file_size) {
  struct efi_file_protocol* file = open_kernel_file(st, image_handle);
  uint8_t* buffer = read_entire_kernel_file(st, file, file_size);
  (void)file->close(file);

  return buffer;
}
