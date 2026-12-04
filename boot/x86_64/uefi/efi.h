#ifndef AETHER_BOOT_EFI_H
#define AETHER_BOOT_EFI_H

#include <stdint.h>

/// \file
/// \brief UEFI ABI declarations for x86-64.
/// Preserve field order and alignment. Unused function pointers use
/// pointer-sized placeholders.
/// https://uefi.org/specs/UEFI/2.11/04_EFI_System_Table.html
#define EFIAPI __attribute__((ms_abi))

#define EFI_SUCCESS 0ULL
#define EFI_BUFFER_TOO_SMALL 0x8000000000000005ULL

#define EFI_ERROR(status) (((status) & 0x8000000000000000ULL) != 0)

#define EFI_FILE_MODE_READ 0x0000000000000001ULL

#define EFI_ALLOCATE_ANY_PAGES 0
#define EFI_ALLOCATE_MAX_ADDRESS 1
#define EFI_ALLOCATE_ADDRESS 2

#define EFI_LOADER_DATA 2

typedef uint16_t efi_char16_t;
typedef uint64_t efi_physical_address_t;
typedef uint64_t efi_virtual_address_t;
typedef uint64_t efi_status_t;
typedef uint64_t efi_uintn_t;
typedef uint32_t efi_uint32_t;
typedef void* efi_handle_t;
typedef void* efi_event_t;

struct efi_guid {
  uint32_t data1;
  uint16_t data2;
  uint16_t data3;
  uint8_t data4[8];
};

struct efi_table_header {
  uint64_t signature;
  uint32_t revision;
  uint32_t header_size;
  uint32_t crc32;
  uint32_t reserved;
};

struct efi_simple_text_output_protocol {
  void* reset;
  efi_status_t(EFIAPI* output_string)(
      struct efi_simple_text_output_protocol* self, const efi_char16_t* string);
};

struct efi_configuration_table {
  struct efi_guid vendor_guid;
  void* vendor_table;
};

struct efi_boot_services {
  struct efi_table_header hdr;
  void* raise_tpl;
  void* restore_tpl;
  efi_status_t(EFIAPI* allocate_pages)(uint32_t type, uint32_t memory_type,
                                       efi_uintn_t pages,
                                       efi_physical_address_t* memory);
  efi_status_t(EFIAPI* free_pages)(efi_physical_address_t memory,
                                   efi_uintn_t pages);
  efi_status_t(EFIAPI* get_memory_map)(efi_uintn_t* memory_map_size,
                                       void* memory_map, efi_uintn_t* map_key,
                                       efi_uintn_t* descriptor_size,
                                       uint32_t* descriptor_version);
  efi_status_t(EFIAPI* allocate_pool)(uint32_t pool_type, efi_uintn_t size,
                                      void** buffer);
  efi_status_t(EFIAPI* free_pool)(void* buffer);
  void* create_event;
  void* set_timer;
  void* wait_for_event;
  void* signal_event;
  void* close_event;
  void* check_event;
  void* install_protocol_interface;
  void* reinstall_protocol_interface;
  void* uninstall_protocol_interface;
  efi_status_t(EFIAPI* handle_protocol)(efi_handle_t handle,
                                        const struct efi_guid* protocol,
                                        void** interface);
  void* reserved;
  void* register_protocol_notify;
  void* locate_handle;
  void* locate_device_path;
  void* install_configuration_table;
  void* load_image;
  void* start_image;
  void* exit;
  void* unload_image;
  efi_status_t(EFIAPI* exit_boot_services)(efi_handle_t image_handle,
                                           efi_uintn_t map_key);
  void* get_next_monotonic_count;
  void* stall;
  efi_status_t(EFIAPI* set_watchdog_timer)(efi_uintn_t timeout,
                                           uint64_t watchdog_code,
                                           efi_uintn_t data_size,
                                           efi_char16_t* watchdog_data);
  void* connect_controller;
  void* disconnect_controller;
  void* open_protocol;
  void* close_protocol;
  void* open_protocol_information;
  void* protocols_per_handle;
  void* locate_handle_buffer;
  efi_status_t(EFIAPI* locate_protocol)(const struct efi_guid* protocol,
                                        void* registration, void** interface);
  void* install_multiple_protocol_interfaces;
  void* uninstall_multiple_protocol_interfaces;
  void* calculate_crc32;
  void* copy_mem;
  void* set_mem;
  void* create_event_ex;
};

struct efi_system_table {
  struct efi_table_header hdr;
  efi_char16_t* firmware_vendor;
  uint32_t firmware_revision;
  efi_handle_t console_in_handle;
  void* con_in;
  efi_handle_t console_out_handle;
  struct efi_simple_text_output_protocol* con_out;
  efi_handle_t standard_error_handle;
  struct efi_simple_text_output_protocol* std_err;
  void* runtime_services;
  struct efi_boot_services* boot_services;
  efi_uintn_t number_of_table_entries;
  struct efi_configuration_table* configuration_table;
};

struct efi_loaded_image_protocol {
  uint32_t revision;
  efi_handle_t parent_handle;
  struct efi_system_table* system_table;
  efi_handle_t device_handle;
  void* file_path;
  void* reserved;
  uint32_t load_options_size;
  void* load_options;
  void* image_base;
  uint64_t image_size;
  uint32_t image_code_type;
  uint32_t image_data_type;
  efi_status_t(EFIAPI* unload)(efi_handle_t image_handle);
};

struct efi_file_protocol {
  uint64_t revision;
  efi_status_t(EFIAPI* open)(struct efi_file_protocol* self,
                             struct efi_file_protocol** new_handle,
                             const efi_char16_t* file_name, uint64_t open_mode,
                             uint64_t attributes);
  efi_status_t(EFIAPI* close)(struct efi_file_protocol* self);
  efi_status_t(EFIAPI* delete)(struct efi_file_protocol* self);
  efi_status_t(EFIAPI* read)(struct efi_file_protocol* self,
                             efi_uintn_t* buffer_size, void* buffer);
  efi_status_t(EFIAPI* write)(struct efi_file_protocol* self,
                              efi_uintn_t* buffer_size, void* buffer);
  efi_status_t(EFIAPI* get_position)(struct efi_file_protocol* self,
                                     uint64_t* position);
  efi_status_t(EFIAPI* set_position)(struct efi_file_protocol* self,
                                     uint64_t position);
  efi_status_t(EFIAPI* get_info)(struct efi_file_protocol* self,
                                 const struct efi_guid* information_type,
                                 efi_uintn_t* buffer_size, void* buffer);
  efi_status_t(EFIAPI* set_info)(struct efi_file_protocol* self,
                                 const struct efi_guid* information_type,
                                 efi_uintn_t buffer_size, void* buffer);
  efi_status_t(EFIAPI* flush)(struct efi_file_protocol* self);
};

struct efi_simple_file_system_protocol {
  uint64_t revision;
  efi_status_t(EFIAPI* open_volume)(
      struct efi_simple_file_system_protocol* self,
      struct efi_file_protocol** root);
};

struct efi_time {
  uint16_t year;
  uint8_t month;
  uint8_t day;
  uint8_t hour;
  uint8_t minute;
  uint8_t second;
  uint8_t pad1;
  uint32_t nanosecond;
  int16_t time_zone;
  uint8_t daylight;
  uint8_t pad2;
};

struct efi_file_info {
  uint64_t size;
  uint64_t file_size;
  uint64_t physical_size;
  struct efi_time create_time;
  struct efi_time last_access_time;
  struct efi_time modification_time;
  uint64_t attribute;
  efi_char16_t file_name[1];
};

struct efi_pixel_bitmask {
  uint32_t red_mask;
  uint32_t green_mask;
  uint32_t blue_mask;
  uint32_t reserved_mask;
};

struct efi_graphics_output_mode_information {
  uint32_t version;
  uint32_t horizontal_resolution;
  uint32_t vertical_resolution;
  uint32_t pixel_format;
  struct efi_pixel_bitmask pixel_information;
  uint32_t pixels_per_scan_line;
};

struct efi_graphics_output_protocol_mode {
  uint32_t max_mode;
  uint32_t mode;
  struct efi_graphics_output_mode_information* info;
  efi_uintn_t size_of_info;
  efi_physical_address_t frame_buffer_base;
  efi_uintn_t frame_buffer_size;
};

struct efi_graphics_output_protocol {
  void* query_mode;
  void* set_mode;
  void* blt;
  struct efi_graphics_output_protocol_mode* mode;
};

#endif
