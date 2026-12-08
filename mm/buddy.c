#include <stddef.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "core/panic.h"
#include "core/spinlock.h"
#include "drivers/tty/serial/serial.h"
#include "mm/page.h"
#include "mm/pmm_internal.h"

struct free_area {
  struct page *head;
  uint64_t blocks;
};

struct zone {
  struct free_area area[PMM_MAX_ORDER + 1U];
  uint64_t free_pages; ///< \brief atomic; buddy plus PCP, excludes live allocations
  uint64_t pcp_pages;
  uint64_t refills;
  uint64_t drains;
};

struct pcp {
  spinlock_t lock;
  struct page *head;
  unsigned count;
};

/// \brief PCP locks may nest buddy_lock; the reverse is forbidden, including drain.
/// All locks are IRQ-safe. There is no sleeping, heap allocation or VMM call
/// on these paths, so VMM -> PMM and ISR reaper callers retain their contract.
static spinlock_t buddy_lock = SPINLOCK_INIT;
static struct zone zones[PMM_ZONE_COUNT];
static struct pcp pcps[MAX_CPUS][PMM_ZONE_COUNT];
static bool ready;
static bool pcp_enabled;
static uint64_t nr_pages;

bool pmm_buddy_ready(void) { return __atomic_load_n(&ready, __ATOMIC_ACQUIRE); }

static void area_add(struct page *page, unsigned order) {
  struct free_area *area = &zones[page->zone_id].area[order];
  __atomic_store_n(&page->usage, PAGE_USAGE_BUDDY, __ATOMIC_RELAXED);
  page->order = order;
  page->owner.free.prev = NULL;
  page->owner.free.next = area->head;
  if (area->head) {
    area->head->owner.free.prev = page;
  }
  area->head = page;
  ++area->blocks;
}

static void area_remove(struct page *page) {
  struct free_area *area = &zones[page->zone_id].area[page->order];
  if (page->owner.free.prev) {
    page->owner.free.prev->owner.free.next = page->owner.free.next;
  } else {
    area->head = page->owner.free.next;
  }
  if (page->owner.free.next) {
    page->owner.free.next->owner.free.prev = page->owner.free.prev;
  }
  --area->blocks;
  __atomic_store_n(&page->usage, PAGE_USAGE_FREE, __ATOMIC_RELAXED);
  page->owner.free.next = page->owner.free.prev = NULL;
}

/// \brief Called with buddy_lock held (or single-CPU during handoff). Only a free
/// block head can merge; holes, tails, reserved and PCP pages never qualify.
///
/// \param page Page descriptor.
/// \param order Base-two logarithm of the allocation size in pages.
/// \return No value.
static void buddy_return(struct page *page, unsigned order) {
  uint64_t pfn = page_to_pfn(page);
  unsigned zone = page->zone_id;
  while (order < PMM_MAX_ORDER) {
    uint64_t other_pfn = pfn ^ (1ULL << order);
    if (other_pfn >= nr_pages) {
      break;
    }
    struct page *other = pfn_to_page(other_pfn);
    if (other->zone_id != zone ||
        __atomic_load_n(&other->usage, __ATOMIC_RELAXED) != PAGE_USAGE_BUDDY ||
        other->order != order) {
      break;
    }
    area_remove(other);
    if (other_pfn < pfn) {
      pfn = other_pfn;
    }
    ++order;
  }
  area_add(pfn_to_page(pfn), order);
}

static struct page *buddy_take(unsigned zone, unsigned order) {
  unsigned found = order;
  while (found <= PMM_MAX_ORDER && !zones[zone].area[found].head) {
    ++found;
  }
  if (found > PMM_MAX_ORDER) {
    return NULL;
  }
  struct page *page = zones[zone].area[found].head;
  uint64_t pfn = page_to_pfn(page);
  area_remove(page);
  while (found > order) {
    --found;
    area_add(pfn_to_page(pfn + (1ULL << found)), found);
  }
  page->order = order;
  return page;
}

static uint64_t own_block(struct page *page, unsigned order) {
  uint64_t pfn = page_to_pfn(page);
  __atomic_store_n(&page->usage, PAGE_USAGE_ALLOCATED, __ATOMIC_RELAXED);
  page->order = order;
  page->owner.free.next = page->owner.free.prev = NULL;
  for (uint64_t i = 1; i < (1ULL << order); ++i) {
    struct page *tail = pfn_to_page(pfn + i);
    __atomic_store_n(&tail->usage, PAGE_USAGE_TAIL, __ATOMIC_RELAXED);
    tail->order = 0;
    tail->owner.head_pfn = pfn;
  }
  page_note_alloc(pfn * OS_PAGE_SIZE);
  __atomic_fetch_sub(&zones[page->zone_id].free_pages, 1ULL << order,
                     __ATOMIC_RELAXED);
  return pfn * OS_PAGE_SIZE;
}

/// \brief Disable migration before selecting the CPU's cache, including in early
/// boot. pcp_enabled is published only after the BSP maps the LAPIC.
///
/// \param zone Zone.
/// \param flags Flags controlling the operation.
/// \return Result of type struct pcp *.
static struct pcp *local_pcp_lock(unsigned zone, uint64_t *flags) {
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(*flags)::"memory");
  uint32_t cpu = lapic_id();
  if (cpu >= MAX_CPUS) {
    panic("PMM: CPU outside PCP array");
  }
  struct pcp *pcp = &pcps[cpu][zone];
  spinlock_acquire(&pcp->lock);
  return pcp;
}

static void pcp_push(struct pcp *pcp, struct page *page) {
  __atomic_store_n(&page->usage, PAGE_USAGE_PCP, __ATOMIC_RELAXED);
  page->order = 0;
  page->owner.free.prev = NULL;
  page->owner.free.next = pcp->head;
  pcp->head = page;
  ++pcp->count;
  __atomic_fetch_add(&zones[page->zone_id].pcp_pages, 1U, __ATOMIC_RELAXED);
}

static struct page *pcp_pop(struct pcp *pcp) {
  struct page *page = pcp->head;
  pcp->head = page->owner.free.next;
  --pcp->count;
  __atomic_store_n(&page->usage, PAGE_USAGE_FREE, __ATOMIC_RELAXED);
  page->owner.free.next = NULL;
  __atomic_fetch_sub(&zones[page->zone_id].pcp_pages, 1U, __ATOMIC_RELAXED);
  return page;
}

/// \brief Caller owns the PCP lock with IRQs disabled.
///
/// \param pcp Pcp.
/// \param zone Zone.
/// \param count Number of elements to process.
/// \return No value.
static void pcp_drain(struct pcp *pcp, unsigned zone, unsigned count) {
  if (!pcp->count) {
    return;
  }
  spinlock_acquire(&buddy_lock);
  for (unsigned i = 0; i < count && pcp->count; ++i) {
    buddy_return(pcp_pop(pcp), 0);
  }
  __atomic_fetch_add(&zones[zone].drains, 1U, __ATOMIC_RELAXED);
  spinlock_release(&buddy_lock);
}

static uint64_t alloc_from_zone(unsigned zone, unsigned order) {
  if (order == 0 && __atomic_load_n(&pcp_enabled, __ATOMIC_ACQUIRE)) {
    uint64_t flags;
    struct pcp *pcp = local_pcp_lock(zone, &flags);
    if (!pcp->count) {
      spinlock_acquire(&buddy_lock);
      for (unsigned i = 0; i < PMM_PCP_BATCH; ++i) {
        struct page *page = buddy_take(zone, 0);
        if (!page) {
          break;
        }
        pcp_push(pcp, page);
      }
      if (pcp->count) {
        __atomic_fetch_add(&zones[zone].refills, 1U, __ATOMIC_RELAXED);
      }
      spinlock_release(&buddy_lock);
    }
    uint64_t phys = pcp->count ? own_block(pcp_pop(pcp), 0) : PMM_ALLOC_FAILED;
    spinlock_release_irqrestore(&pcp->lock, flags);
    return phys;
  }
  uint64_t flags = spinlock_acquire_irqsave(&buddy_lock);
  struct page *page = buddy_take(zone, order);
  uint64_t phys = page ? own_block(page, order) : PMM_ALLOC_FAILED;
  spinlock_release_irqrestore(&buddy_lock, flags);
  return phys;
}

void pmm_drain_pcp(void) {
  if (!pmm_buddy_ready()) {
    return;
  }
  for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
    for (unsigned zone = 0; zone < PMM_ZONE_COUNT; ++zone) {
      struct pcp *pcp = &pcps[cpu][zone];
      uint64_t flags = spinlock_acquire_irqsave(&pcp->lock);
      pcp_drain(pcp, zone, PMM_PCP_HIGH);
      spinlock_release_irqrestore(&pcp->lock, flags);
    }
  }
}

uint64_t pmm_buddy_alloc(unsigned order, unsigned alloc_flags) {
  /// \brief Retry once after draining remote caches: free order-0 pages must not
  /// remain stranded on idle CPUs while a contiguous allocation fails.
  for (unsigned attempt = 0; attempt < 2U; ++attempt) {
    if (!(alloc_flags & PMM_DMA32)) {
      uint64_t phys = alloc_from_zone(PMM_ZONE_NORMAL, order);
      if (phys != PMM_ALLOC_FAILED) {
        return phys;
      }
    }
    uint64_t phys = alloc_from_zone(PMM_ZONE_DMA32, order);
    if (phys != PMM_ALLOC_FAILED) {
      return phys;
    }
    if (attempt == 0) {
      pmm_drain_pcp();
    }
  }
  return PMM_ALLOC_FAILED;
}

void pmm_buddy_put(uint64_t phys, unsigned expected_order) {
  if (phys % OS_PAGE_SIZE || phys >= page_managed_top()) {
    panic("PMM: invalid page release");
  }
  struct page *page = pfn_to_page(phys / OS_PAGE_SIZE);
  if (page_is_reserved(page) ||
      __atomic_load_n(&page->usage, __ATOMIC_RELAXED) != PAGE_USAGE_ALLOCATED) {
    panic("PMM: release of reserved, free or tail page");
  }
  unsigned order = page->order;
  if (expected_order != PMM_ANY_ORDER && expected_order != order) {
    panic("PMM: release order does not match allocation");
  }
  if (!page_note_free(phys)) {
    return;
  }
  /// \brief The successful 1 -> 0 transition grants exclusive ownership.
  for (uint64_t i = 0; i < (1ULL << order); ++i) {
    struct page *p = pfn_to_page(phys / OS_PAGE_SIZE + i);
    __atomic_store_n(&p->usage, PAGE_USAGE_FREE, __ATOMIC_RELAXED);
    p->order = 0;
    p->owner.free.next = p->owner.free.prev = NULL;
  }
  unsigned zone = page->zone_id;
  if (order == 0 && __atomic_load_n(&pcp_enabled, __ATOMIC_ACQUIRE)) {
    uint64_t flags;
    struct pcp *pcp = local_pcp_lock(zone, &flags);
    pcp_push(pcp, page);
    __atomic_fetch_add(&zones[zone].free_pages, 1U, __ATOMIC_RELAXED);
    if (pcp->count >= PMM_PCP_HIGH) {
      pcp_drain(pcp, zone, PMM_PCP_BATCH);
    }
    spinlock_release_irqrestore(&pcp->lock, flags);
  } else {
    uint64_t flags = spinlock_acquire_irqsave(&buddy_lock);
    buddy_return(page, order);
    __atomic_fetch_add(&zones[zone].free_pages, 1ULL << order,
                       __ATOMIC_RELAXED);
    spinlock_release_irqrestore(&buddy_lock, flags);
  }
}

uint64_t pmm_buddy_free_count(void) {
  uint64_t count = 0;
  for (unsigned zone = 0; zone < PMM_ZONE_COUNT; ++zone) {
    count += __atomic_load_n(&zones[zone].free_pages, __ATOMIC_RELAXED);
  }
  return count;
}

bool pmm_get_zone_stats(enum pmm_zone_id zone, struct pmm_zone_stats *stats) {
  if (!pmm_buddy_ready() || (unsigned)zone >= PMM_ZONE_COUNT || !stats) {
    return false;
  }
  uint64_t flags = spinlock_acquire_irqsave(&buddy_lock);
  for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
    stats->buddy_blocks[order] = zones[zone].area[order].blocks;
  }
  stats->free_pages =
      __atomic_load_n(&zones[zone].free_pages, __ATOMIC_RELAXED);
  stats->pcp_pages = __atomic_load_n(&zones[zone].pcp_pages, __ATOMIC_RELAXED);
  stats->pcp_refills = __atomic_load_n(&zones[zone].refills, __ATOMIC_RELAXED);
  stats->pcp_drains = __atomic_load_n(&zones[zone].drains, __ATOMIC_RELAXED);
  spinlock_release_irqrestore(&buddy_lock, flags);
  return true;
}

void pmm_finish_init(void) {
  if (!page_ready() || pmm_buddy_ready()) {
    panic("PMM: invalid buddy handoff");
  }
  uint64_t expected_free = pmm_free_pages();
  nr_pages = page_managed_top() / OS_PAGE_SIZE;
  for (uint64_t pfn = 0; pfn < nr_pages; ++pfn) {
    struct page *page = pfn_to_page(pfn);
    page->zone_id =
        pfn < PMM_DMA32_LIMIT / OS_PAGE_SIZE ? PMM_ZONE_DMA32 : PMM_ZONE_NORMAL;
    if (!page_is_reserved(page) && page_count(page) == 0) {
      ++zones[page->zone_id].free_pages;
    }
  }
  /// \brief Ascending PFNs make every coalescing partner already initialized.
  /// The bootstrap bitmap is never consulted again after this handoff.
  for (uint64_t pfn = 0; pfn < nr_pages; ++pfn) {
    struct page *page = pfn_to_page(pfn);
    if (!page_is_reserved(page) && page_count(page) == 0) {
      buddy_return(page, 0);
    }
  }
  if (pmm_buddy_free_count() != expected_free) {
    panic("PMM: buddy handoff lost free pages");
  }
  __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
  serial_write("pmm: buddy ready, DMA32 free=");
  serial_write_dec(zones[PMM_ZONE_DMA32].free_pages);
  serial_write(" NORMAL free=");
  serial_write_dec(zones[PMM_ZONE_NORMAL].free_pages);
  serial_write("\n");
}

void pmm_enable_pcp(void) {
  if (!pmm_buddy_ready()) {
    panic("PMM: PCP enabled before buddy");
  }
  __atomic_store_n(&pcp_enabled, true, __ATOMIC_RELEASE);
}
