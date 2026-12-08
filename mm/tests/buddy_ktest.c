#include <stddef.h>

#include <aether/page.h>
#include <aether/pmm.h>
#include <asm/vmm.h>
#include <aether/ktest/ktest.h>

static void snapshot(struct pmm_zone_stats stats[PMM_ZONE_COUNT]) {
  pmm_drain_pcp();
  uint64_t free = 0;
  for (unsigned z = 0; z < PMM_ZONE_COUNT; ++z) {
    KTEST_ASSERT(pmm_get_zone_stats(z, &stats[z]));
    KTEST_ASSERT(stats[z].pcp_pages == 0);
    uint64_t sum = 0;
    for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
      sum += stats[z].buddy_blocks[order] << order;
    }
    KTEST_ASSERT(sum == stats[z].free_pages);
    free += sum;
  }
  KTEST_ASSERT(free == pmm_free_pages());
}

void test_buddy_run(void) {
  ktest_suite("buddy");
  struct pmm_zone_stats before[PMM_ZONE_COUNT];
  struct pmm_zone_stats after[PMM_ZONE_COUNT];
  snapshot(before);
  uint64_t free = pmm_free_pages();
  KTEST_ASSERT(pmm_alloc_pages(PMM_MAX_ORDER + 1U, PMM_KERNEL) ==
               PMM_ALLOC_FAILED);
  KTEST_ASSERT(pmm_alloc_pages(0, 1U << 31) == PMM_ALLOC_FAILED);
  KTEST_ASSERT(!pmm_get_zone_stats(PMM_ZONE_COUNT, &after[0]));
  KTEST_ASSERT(!pmm_get_zone_stats(PMM_ZONE_DMA32, NULL));
  KTEST_ASSERT(pmm_free_pages() == free);

  /// \brief Keep different orders live simultaneously: ranges must be disjoint,
  /// aligned, physically contiguous, and independently reference-counted.
  uint64_t blocks[PMM_MAX_ORDER + 1U];
  uint64_t used = 0;
  for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
    blocks[order] = pmm_alloc_contig(order);
    KTEST_ASSERT(blocks[order] != PMM_ALLOC_FAILED);
    if (blocks[order] == PMM_ALLOC_FAILED) {
      continue;
    }
    uint64_t count = 1ULL << order;
    uint64_t base = blocks[order];
    KTEST_ASSERT(base % (OS_PAGE_SIZE * count) == 0);
    used += count;
    KTEST_ASSERT(pmm_free_pages() == free - used);
    struct page *head = pfn_to_page(base / OS_PAGE_SIZE);
    KTEST_ASSERT(head->usage == PAGE_USAGE_ALLOCATED);
    KTEST_ASSERT(head->order == order);
    KTEST_ASSERT(page_count(head) == 1);
    for (unsigned j = 0; j < order; ++j) {
      if (blocks[j] != PMM_ALLOC_FAILED) {
        KTEST_ASSERT(base + count * OS_PAGE_SIZE <= blocks[j] ||
                     blocks[j] + (OS_PAGE_SIZE << j) <= base);
      }
    }
    for (uint64_t i = 0; i < count; ++i) {
      uint64_t mapped = 0;
      uint64_t addr = OS_DIRECT_MAP_BASE + base + i * OS_PAGE_SIZE;
      KTEST_ASSERT(vmm_virt_to_phys(addr, &mapped));
      KTEST_ASSERT(mapped == base + i * OS_PAGE_SIZE);
      *(volatile uint64_t *)(uintptr_t)addr = base ^ i;
      if (i) {
        struct page *tail = pfn_to_page(base / OS_PAGE_SIZE + i);
        KTEST_ASSERT(tail->usage == PAGE_USAGE_TAIL);
        KTEST_ASSERT(tail->owner.head_pfn == base / OS_PAGE_SIZE);
        KTEST_ASSERT(page_count(tail) == 0);
        KTEST_ASSERT(!page_get_unless_zero(tail));
      }
    }
  }
  /// \brief Last put on the head owns the entire block, including its tails.
  for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
    if (blocks[order] == PMM_ALLOC_FAILED) {
      continue;
    }
    uint64_t base = blocks[order];
    for (uint64_t i = 0; i < (1ULL << order); ++i) {
      uint64_t addr = OS_DIRECT_MAP_BASE + base + i * OS_PAGE_SIZE;
      KTEST_ASSERT(*(volatile uint64_t *)(uintptr_t)addr == (base ^ i));
    }
    struct page *head = pfn_to_page(base / OS_PAGE_SIZE);
    get_page(head);
    uint64_t held_free = pmm_free_pages();
    pmm_free_contig(base, order);
    KTEST_ASSERT(page_count(head) == 1);
    KTEST_ASSERT(pmm_free_pages() == held_free);
    put_page(head);
    KTEST_ASSERT(pmm_free_pages() == held_free + (1ULL << order));
  }
  snapshot(after);
  for (unsigned z = 0; z < PMM_ZONE_COUNT; ++z) {
    KTEST_ASSERT(after[z].free_pages == before[z].free_pages);
    /// \brief Restoring the exact normalized histogram checks split/merge, not
    /// merely the aggregate number of free pages.
    for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
      KTEST_ASSERT(after[z].buddy_blocks[order] ==
                   before[z].buddy_blocks[order]);
    }
  }

  /// \brief Zone preference and DMA32 are also exercised on the >4-GiB test leg.
  uint64_t phys = pmm_alloc_pages(0, PMM_KERNEL);
  KTEST_ASSERT(phys != PMM_ALLOC_FAILED);
  if (phys != PMM_ALLOC_FAILED) {
    KTEST_ASSERT((phys >= PMM_DMA32_LIMIT) ==
                 (before[PMM_ZONE_NORMAL].free_pages != 0));
    pmm_free_page(phys);
  }

  /// \brief Force multiple PCP refills and high-watermark drains.
  snapshot(before);
  uint64_t pages[PMM_PCP_HIGH * 2U];
  for (unsigned i = 0; i < PMM_PCP_HIGH * 2U; ++i) {
    pages[i] = pmm_alloc_pages(0, PMM_ATOMIC | PMM_DMA32);
    KTEST_ASSERT(pages[i] != PMM_ALLOC_FAILED);
    KTEST_ASSERT(pages[i] < PMM_DMA32_LIMIT);
    for (unsigned j = 0; j < i; ++j) {
      KTEST_ASSERT(pages[i] != pages[j]);
    }
  }
  for (unsigned i = 0; i < PMM_PCP_HIGH * 2U; ++i) {
    if (pages[i] != PMM_ALLOC_FAILED) {
      pmm_free_page(pages[i]);
    }
  }
  KTEST_ASSERT(pmm_get_zone_stats(PMM_ZONE_DMA32, &after[0]));
  KTEST_ASSERT(after[0].pcp_refills > before[0].pcp_refills);
  KTEST_ASSERT(after[0].pcp_drains > before[0].pcp_drains);
  KTEST_ASSERT(after[0].pcp_pages < PMM_PCP_HIGH);
  snapshot(after);
  for (unsigned z = 0; z < PMM_ZONE_COUNT; ++z) {
    KTEST_ASSERT(after[z].free_pages == before[z].free_pages);
    for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
      KTEST_ASSERT(after[z].buddy_blocks[order] ==
                   before[z].buddy_blocks[order]);
    }
  }
  /// \brief Exhaust only DMA32, using allocated block contents as our bookkeeping
  /// so the test itself needs no heap or auxiliary PMM allocations. At this
  /// point no test worker threads exist. This also forces the automatic PCP
  /// drain/retry path, and checks that DMA32 never borrows NORMAL pages.
  snapshot(before);
  phys = pmm_alloc_pages(0, PMM_DMA32 | PMM_ATOMIC);
  KTEST_ASSERT(phys != PMM_ALLOC_FAILED);
  if (phys != PMM_ALLOC_FAILED) {
    pmm_free_page(phys); ///< \brief seed the local PCP before exhausting buddy
  }
  struct held_block {
    uint64_t next;
    unsigned order;
  };
  uint64_t held = PMM_ALLOC_FAILED;
  uint64_t held_pages = 0;
  for (int order = PMM_MAX_ORDER; order >= 0; --order) {
    uint64_t limit = (before[PMM_ZONE_DMA32].free_pages >> order) + 1U;
    bool exhausted = false;
    for (uint64_t i = 0; i < limit; ++i) {
      phys = pmm_alloc_pages((unsigned)order, PMM_DMA32 | PMM_ATOMIC);
      if (phys == PMM_ALLOC_FAILED) {
        exhausted = true;
        break;
      }
      KTEST_ASSERT(phys + (OS_PAGE_SIZE << order) <= PMM_DMA32_LIMIT);
      struct held_block *block = (void *)(uintptr_t)(OS_DIRECT_MAP_BASE + phys);
      block->next = held;
      block->order = (unsigned)order;
      held = phys;
      held_pages += 1ULL << order;
    }
    KTEST_ASSERT(exhausted);
  }
  KTEST_ASSERT(held_pages == before[PMM_ZONE_DMA32].free_pages);
  KTEST_ASSERT(pmm_get_zone_stats(PMM_ZONE_DMA32, &after[0]));
  KTEST_ASSERT(after[0].free_pages == 0);
  KTEST_ASSERT(after[0].pcp_pages == 0);
  KTEST_ASSERT(after[0].pcp_drains > before[0].pcp_drains);
  KTEST_ASSERT(pmm_alloc_pages(0, PMM_DMA32 | PMM_ATOMIC) == PMM_ALLOC_FAILED);
  phys = pmm_alloc_pages(0, PMM_KERNEL);
  KTEST_ASSERT((phys != PMM_ALLOC_FAILED) ==
               (before[PMM_ZONE_NORMAL].free_pages != 0));
  if (phys != PMM_ALLOC_FAILED) {
    KTEST_ASSERT(phys >= PMM_DMA32_LIMIT);
    pmm_free_page(phys);
  }
  while (held != PMM_ALLOC_FAILED) {
    struct held_block *block = (void *)(uintptr_t)(OS_DIRECT_MAP_BASE + held);
    uint64_t next = block->next;
    unsigned order = block->order;
    pmm_free_contig(held, order);
    held = next;
  }
  snapshot(after);
  for (unsigned z = 0; z < PMM_ZONE_COUNT; ++z) {
    KTEST_ASSERT(after[z].free_pages == before[z].free_pages);
    for (unsigned order = 0; order <= PMM_MAX_ORDER; ++order) {
      KTEST_ASSERT(after[z].buddy_blocks[order] ==
                   before[z].buddy_blocks[order]);
    }
  }
}
