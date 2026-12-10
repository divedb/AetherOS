#include <aether/page.h>
#include <aether/panic.h>
#include <aether/pmm.h>
#include <aether/serial.h>
#include <aether/spinlock.h>
#include <stddef.h>
#include <stdint.h>

#include "internal.h"

/// \brief IRQ-safe: reached from the heap's expand() which can run in the timer
/// ISR.
static spinlock_t pmm_lock = SPINLOCK_INIT;

#define PMM_MAX_PHYS_BYTES OS_EARLY_DIRECT_MAP_SIZE
#define PMM_MAX_PAGES (PMM_MAX_PHYS_BYTES / OS_PAGE_SIZE)
#define BITMAP_WORD_BITS 64ULL
#define PMM_BITMAP_WORDS (PMM_MAX_PAGES / BITMAP_WORD_BITS)
/// \brief Firmware maps on real UEFI machines stay well under this; overflowing
/// it would mean silently dropping a usable range from the memmap derive.
#define PMM_MAX_USABLE_RANGES 128U

static uint64_t pmm_bitmap[PMM_BITMAP_WORDS];
static uint64_t pmm_total;
static uint64_t pmm_free;

/// \brief The usable ranges the bitmap was built from, and the highest byte
/// they reach: the memmap's span and derive source (read at boot, before SMP).
static struct {
  uint64_t start;
  uint64_t end;
} pmm_usable[PMM_MAX_USABLE_RANGES];
static uint32_t pmm_usable_count;
static uint64_t pmm_span_top;
static struct {
  uint64_t start, end;
} ram_ranges[1024];
static unsigned ram_range_count;

static void bitmap_set(uint64_t page) {
  pmm_bitmap[page / BITMAP_WORD_BITS] |= 1ULL << (page % BITMAP_WORD_BITS);
}

static void bitmap_clear(uint64_t page) {
  pmm_bitmap[page / BITMAP_WORD_BITS] &= ~(1ULL << (page % BITMAP_WORD_BITS));
}

static bool bitmap_test(uint64_t page) {
  return (pmm_bitmap[page / BITMAP_WORD_BITS] &
          (1ULL << (page % BITMAP_WORD_BITS))) != 0;
}

static void mark_range_free(uint64_t start, uint64_t end) {
  if (start >= PMM_MAX_PHYS_BYTES) {
    return;
  }
  if (end > PMM_MAX_PHYS_BYTES) {
    end = PMM_MAX_PHYS_BYTES;
  }

  uint64_t first_page = (start + OS_PAGE_SIZE - 1ULL) / OS_PAGE_SIZE;
  uint64_t last_page = end / OS_PAGE_SIZE;
  for (uint64_t page = first_page; page < last_page; ++page) {
    if (bitmap_test(page)) {
      bitmap_clear(page);
      ++pmm_free;
    }
  }
}

static void mark_range_used(uint64_t start, uint64_t end) {
  if (start >= PMM_MAX_PHYS_BYTES) {
    return;
  }
  if (end > PMM_MAX_PHYS_BYTES) {
    end = PMM_MAX_PHYS_BYTES;
  }

  uint64_t first_page = start / OS_PAGE_SIZE;
  uint64_t last_page = (end + OS_PAGE_SIZE - 1ULL) / OS_PAGE_SIZE;
  for (uint64_t page = first_page; page < last_page; ++page) {
    if (!bitmap_test(page)) {
      bitmap_set(page);
      --pmm_free;
    }
  }
}

void pmm_init(const struct os_boot_info* boot_info) {
  for (uint64_t i = 0; i < PMM_BITMAP_WORDS; ++i) {
    pmm_bitmap[i] = UINT64_MAX;
  }
  pmm_total =
      0;  ///< \brief set from the memory map below, not from the bitmap span
  pmm_free = 0;

  const uint8_t* map = (const uint8_t*)(uintptr_t)boot_info->memory_map;
  for (uint64_t offset = 0; offset < boot_info->memory_map_size;
       offset += boot_info->memory_descriptor_size) {
    const struct os_uefi_memory_descriptor* desc =
        (const struct os_uefi_memory_descriptor*)(map + offset);
    if ((desc->type >= OS_EFI_LOADER_CODE &&
         desc->type <= OS_EFI_ACPI_MEMORY_NVS) ||
        desc->type == OS_EFI_PAL_CODE ||
        desc->type == OS_EFI_PERSISTENT_MEMORY) {
      if (ram_range_count == sizeof(ram_ranges) / sizeof(ram_ranges[0]) ||
          desc->number_of_pages >
              (UINT64_MAX - desc->physical_start) / OS_PAGE_SIZE)
        panic("PMM: invalid or excessive RAM ranges");
      ram_ranges[ram_range_count].start = desc->physical_start;
      ram_ranges[ram_range_count++].end =
          desc->physical_start + desc->number_of_pages * OS_PAGE_SIZE;
    }
    /// \brief EFI_LOADER_DATA is deliberately NOT reclaimed: the bootloader
    /// allocates the kernel's page tables, boot_info, and the UEFI
    /// memory map there, and the kernel keeps using them after
    /// ExitBootServices.  Freeing them would let the PMM hand out the
    /// kernel's own live page tables. LOADER_CODE (the bootloader image)
    /// and boot-services memory are safe to reclaim.
    if (desc->type == OS_EFI_CONVENTIONAL_MEMORY ||
        desc->type == OS_EFI_LOADER_CODE ||
        desc->type == OS_EFI_BOOT_SERVICES_CODE ||
        desc->type == OS_EFI_BOOT_SERVICES_DATA) {
      uint64_t start = desc->physical_start;
      uint64_t end = start + desc->number_of_pages * OS_PAGE_SIZE;
      if (start < PMM_MAX_PHYS_BYTES) {
        uint64_t clip = (end < PMM_MAX_PHYS_BYTES) ? end : PMM_MAX_PHYS_BYTES;
        if (pmm_usable_count >= PMM_MAX_USABLE_RANGES) {
          panic("PMM: too many usable memory ranges");
        }
        pmm_usable[pmm_usable_count].start = start;
        pmm_usable[pmm_usable_count].end = clip;
        ++pmm_usable_count;
        if (clip > pmm_span_top) {
          pmm_span_top = clip;
        }
      }
      mark_range_free(start, end);
    }
  }

  /// \brief Everything the memory map said was usable: this, not PMM_MAX_PAGES,
  /// is the machine's installed RAM.  Reporting the bitmap span made `free`
  /// claim 64 GiB on a 512 MiB machine.  Memory above the bitmap's reach is not
  /// counted, since the PMM cannot hand it out either.
  pmm_total = pmm_free;

  mark_range_used(0, 0x100000ULL);
  mark_range_used(boot_info->kernel_phys_start, boot_info->kernel_phys_end);
  mark_range_used(boot_info->page_table_root,
                  boot_info->page_table_root + OS_PAGE_SIZE);

  serial_write("pmm: total_pages=");
  serial_write_dec(pmm_total);
  serial_write(" free_pages=");
  serial_write_dec(pmm_free);
  serial_write("\n");

  if (pmm_free == 0) {
    panic("PMM found no free pages");
  }
}

uint64_t pmm_alloc_pages(unsigned order, unsigned alloc_flags) {
  if (order > PMM_MAX_ORDER || (alloc_flags & ~(PMM_ATOMIC | PMM_DMA32))) {
    return PMM_ALLOC_FAILED;
  }
  if (pmm_buddy_ready()) {
    return pmm_buddy_alloc(order, alloc_flags);
  }
  if (order != 0) {
    return PMM_ALLOC_FAILED;
  }
  uint64_t flags = spinlock_acquire_irqsave(&pmm_lock);
  uint64_t words = (alloc_flags & PMM_DMA32)
                       ? PMM_DMA32_LIMIT / OS_PAGE_SIZE / BITMAP_WORD_BITS
                       : PMM_BITMAP_WORDS;
  for (uint64_t word = 0; word < words; ++word) {
    if (pmm_bitmap[word] == UINT64_MAX) {
      continue;
    }
    uint64_t bit = (uint64_t)__builtin_ctzll(~pmm_bitmap[word]);
    uint64_t page = word * BITMAP_WORD_BITS + bit;
    pmm_bitmap[word] |= 1ULL << bit;
    --pmm_free;
    /// \brief Stamps refcount 1 (once the memmap exists): the allocation's own
    /// reference, dropped by a matching pmm_free_page.
    page_note_alloc(page * OS_PAGE_SIZE);
    spinlock_release_irqrestore(&pmm_lock, flags);
    return page * OS_PAGE_SIZE;
  }
  spinlock_release_irqrestore(&pmm_lock, flags);
  return PMM_ALLOC_FAILED;
}

uint64_t pmm_alloc_page(void) { return pmm_alloc_pages(0, PMM_ATOMIC); }

uint64_t pmm_alloc_contig(unsigned order) {
  return pmm_alloc_pages(order, PMM_ATOMIC);
}

void pmm_free_contig(uint64_t phys, unsigned order) {
  if (order > PMM_MAX_ORDER) {
    panic("PMM: invalid contiguous release");
  }
  if (!pmm_buddy_ready()) {
    if (order != 0) {
      panic("PMM: high-order release before buddy initialization");
    }
    pmm_free_page(phys);
    return;
  }
  pmm_buddy_put(phys, order);
}

/// \brief Drops one reference.  A page only returns to the pool when its last
/// reference goes: page_ref_get'd pages survive their allocator's free,
/// which is the hook copy-on-write and shared mappings later hang from.
/// Single-referenced pages -- every allocation today -- free exactly as
/// before, and a free of an already-pooled page still panics.
///
/// \param physical_address Physical address.
/// \return No value.
void pmm_free_page(uint64_t physical_address) {
  if (pmm_buddy_ready()) {
    pmm_buddy_put(physical_address, PMM_ANY_ORDER);
    return;
  }
  if ((physical_address % OS_PAGE_SIZE) != 0 ||
      physical_address >= PMM_MAX_PHYS_BYTES) {
    panic("invalid PMM free");
  }

  uint64_t page = physical_address / OS_PAGE_SIZE;
  uint64_t flags = spinlock_acquire_irqsave(&pmm_lock);
  if (!bitmap_test(page)) {
    spinlock_release_irqrestore(&pmm_lock, flags);
    panic("double PMM free");
  }
  if (page_note_free(physical_address)) {
    bitmap_clear(page);
    ++pmm_free;
  }
  spinlock_release_irqrestore(&pmm_lock, flags);
}

uint64_t pmm_total_pages(void) { return pmm_total; }

uint64_t pmm_free_pages(void) {
  return pmm_buddy_ready() ? pmm_buddy_free_count() : pmm_free;
}

bool pmm_address_in_range(uint64_t physical_address) {
  return physical_address < PMM_MAX_PHYS_BYTES;
}

/// \brief Firmware-range bookkeeping, consumed by the memmap (mm/page.c)
/// Boot-time, single-CPU, unlocked by construction: page_init runs well
/// before smp_init brings the APs up.
///
/// \return Result of type uint64_t.

uint64_t pmm_managed_top(void) { return pmm_span_top; }

uint64_t pmm_usable_range_count(void) { return pmm_usable_count; }

void pmm_usable_range(uint64_t index, uint64_t* start, uint64_t* end) {
  if (index >= pmm_usable_count) {
    panic("PMM: usable range index out of bounds");
  }
  *start = pmm_usable[index].start;
  *end = pmm_usable[index].end;
}

bool pmm_page_is_used(uint64_t physical_address) {
  if (pmm_buddy_ready() || physical_address >= pmm_span_top ||
      physical_address % OS_PAGE_SIZE != 0) {
    panic("PMM: bootstrap bitmap unavailable or invalid address");
  }
  return bitmap_test(physical_address / OS_PAGE_SIZE);
}

bool pmm_range_is_ram(uint64_t start, uint64_t end) {
  for (unsigned i = 0; i < ram_range_count; ++i)
    if (start < ram_ranges[i].end && ram_ranges[i].start < end) return true;
  return false;
}
