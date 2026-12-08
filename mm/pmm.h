#ifndef KERNEL_MEM_PMM_H
#define KERNEL_MEM_PMM_H

#include <stdbool.h>
#include <stdint.h>

#include "os/bootinfo.h"

#define PMM_ALLOC_FAILED UINT64_MAX
#define PMM_MAX_ORDER 10U       ///< \brief inclusive: up to 4 MiB with 4 KiB pages
#define PMM_DMA32_LIMIT (1ULL << 32)
#define PMM_PCP_BATCH 16U
#define PMM_PCP_HIGH 64U

enum pmm_zone_id {
	PMM_ZONE_DMA32,
	PMM_ZONE_NORMAL,
	PMM_ZONE_COUNT,
};

/// \brief Allocation context contract. Neither path sleeps or reclaims yet.
/// ATOMIC forbids future blocking reclaim; DMA32 forbids fallback above 4 GiB.
/// Without DMA32, NORMAL is preferred with DMA32 as fallback.
#define PMM_KERNEL 0U
#define PMM_ATOMIC (1U << 0)
#define PMM_DMA32  (1U << 1)

struct pmm_zone_stats {
	uint64_t free_pages;  ///< \brief includes per-CPU cached pages
	uint64_t buddy_blocks[PMM_MAX_ORDER + 1U];
	uint64_t pcp_pages;
	uint64_t pcp_refills;  ///< \brief batches, not pages
	uint64_t pcp_drains;   ///< \brief batches, not pages
};

void pmm_init(const struct os_boot_info *boot_info);

/// \brief Boot-only: hand off after page_init; enable per-CPU caches after LAPIC init.
///
/// \return No value.
void pmm_finish_init(void);
void pmm_enable_pcp(void);

/// \brief Aligned 2^order-page block. One reference on its head owns the entire
/// allocation. Tail descriptors are not independently referenceable.
/// Before pmm_finish_init only order zero is supported. Invalid flags/order
/// and exhaustion return PMM_ALLOC_FAILED.
///
/// \param order Base-two logarithm of the allocation size in pages.
/// \param alloc_flags Allocation context and zone flags.
/// \return PMM_ALLOC_FAILED.
uint64_t pmm_alloc_pages(unsigned order, unsigned alloc_flags);
uint64_t pmm_alloc_contig(unsigned order); ///< \brief ATOMIC compatibility helper
void pmm_free_contig(uint64_t physical_address, unsigned order);

/// \brief Synchronous cache drain, spinlocks only (no IPI/sleep); also used on
/// allocation failure before retrying buddy. Lock order is PCP -> buddy.
///
/// \return No value.
void pmm_drain_pcp(void);
/// \brief Diagnostic snapshots: PCP counters may change concurrently with the
/// buddy histogram. Exact reconciliation requires quiescent allocators.
///
/// \param zone Zone.
/// \param stats Stats.
/// \return Result of type bool.
bool pmm_get_zone_stats(enum pmm_zone_id zone, struct pmm_zone_stats *stats);
/// \brief IRQ-safe legacy wrapper: pmm_alloc_pages(0, PMM_ATOMIC).
///
/// \return Result of type uint64_t.
uint64_t pmm_alloc_page(void);
/// \brief Drops one reference on the page; it returns to the pool only when the
/// last reference goes (allocations arrive with refcount 1, so a plain
/// alloc/free pair behaves exactly as before). Reserved pages are rejected
/// once the memmap is ready; mappings/TLB users must be retired before the
/// last release. A high-order head releases its whole block at zero. This
/// is the physical-address counterpart of put_page().
///
/// \param physical_address Physical address.
/// \return No value.
void pmm_free_page(uint64_t physical_address);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
bool pmm_address_in_range(uint64_t physical_address);
/// \brief Firmware RAM, including non-allocatable loader/runtime/ACPI ranges.
///
/// \param start Start.
/// \param end End.
/// \return Result of type bool.
bool pmm_range_is_ram(uint64_t start, uint64_t end);

/// \brief Firmware-derived range info for the memmap (mm/page.c).  Boot-time only:
/// valid after pmm_init and unchanged for the kernel's lifetime.
///
/// \return Result of type uint64_t.
uint64_t pmm_managed_top(void);
uint64_t pmm_usable_range_count(void);
void pmm_usable_range(uint64_t index, uint64_t *start, uint64_t *end);
bool pmm_page_is_used(uint64_t physical_address);

#endif

