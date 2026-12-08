#include "mm/vmalloc.h"

#include <stddef.h>

#include "arch/x86_64/cpu.h"
#include "arch/x86_64/smp.h"
#include "core/panic.h"
#include "core/spinlock.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define AREA_COUNT 4096U
#define VM_PAGES (VMALLOC_SIZE / OS_PAGE_SIZE)
enum area_state { UNUSED, BUILDING, LIVE, PENDING, REAPING };
struct area {
  unsigned state, io, cache, refs;
  uint64_t first, pages, guard, size, phys, result;
};
static struct area areas[AREA_COUNT];
static uint64_t bitmap[VM_PAGES / 64];
static spinlock_t area_lock;
static bool irq_on(void) {
  uint64_t f;
  __asm__ volatile("pushfq; pop %0" : "=r"(f));
  return (f & 0x200) != 0;
}
static void bits(uint64_t first, uint64_t count, bool used) {
  for (uint64_t i = first; i < first + count; ++i) {
    if (used)
      bitmap[i / 64] |= 1ULL << (i % 64);
    else
      bitmap[i / 64] &= ~(1ULL << (i % 64));
  }
}
static struct area *reserve(uint64_t size, uint64_t guard, bool io,
                            uint64_t phys, unsigned cache) {
  if (!size || size > VMALLOC_SIZE - 2 * guard * OS_PAGE_SIZE) return NULL;
  uint64_t pages = (size + OS_PAGE_SIZE - 1) / OS_PAGE_SIZE;
  struct area *a = NULL;
  for (unsigned i = 0; i < AREA_COUNT; ++i)
    if (!areas[i].state) {
      a = &areas[i];
      break;
    }
  if (!a) return NULL;
  uint64_t run = 0, total = pages + 2 * guard;
  for (uint64_t i = 0; i < VM_PAGES; ++i) {
    if (bitmap[i / 64] & (1ULL << (i % 64)))
      run = 0;
    else
      ++run;
    if (run != total) continue;
    *a = (struct area){.state = BUILDING,
                       .io = io,
                       .cache = cache,
                       .refs = 1,
                       .first = i + 1 - total,
                       .pages = pages,
                       .guard = guard,
                       .size = size,
                       .phys = phys};
    bits(a->first, total, true);
    a->result = VMALLOC_BASE + (a->first + guard) * OS_PAGE_SIZE;
    return a;
  }
  return NULL;
}
static void discard(struct area *a) {
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  bits(a->first, a->pages + 2 * a->guard, false);
  a->state = UNUSED;
  spinlock_release_irqrestore(&area_lock, f);
}
/// \brief All data pages remain owned until their PTE is cleared and flushed. Page
/// table pages are retained by the VMM for subsequent mappings in this arena.
///
/// \param a A.
/// \param count Number of elements to process.
/// \return No value.
static void unmap_pages(struct area *a, uint64_t count) {
  uint64_t base = VMALLOC_BASE + (a->first + a->guard) * OS_PAGE_SIZE;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t phys;
    if (!vmm_virt_to_phys(base + i * OS_PAGE_SIZE, &phys))
      panic("vmalloc: missing mapping");
    if (!vmm_unmap(base + i * OS_PAGE_SIZE)) panic("vmalloc: unmap failed");
    if (!a->io) pmm_free_page(phys);
  }
}
void vmalloc_reap(void) {
  if (!irq_on() && smp_cpus_online() > 1) return;
  for (unsigned i = 0; i < AREA_COUNT; ++i) {
    uint64_t f = spinlock_acquire_irqsave(&area_lock);
    struct area *a = &areas[i];
    if (a->state != PENDING) {
      spinlock_release_irqrestore(&area_lock, f);
      continue;
    }
    a->state = REAPING;
    spinlock_release_irqrestore(&area_lock, f);
    unmap_pages(a, a->pages);
    discard(a);
  }
}
uint64_t vmalloc_pending(void) {
  uint64_t f = spinlock_acquire_irqsave(&area_lock), n = 0;
  for (unsigned i = 0; i < AREA_COUNT; ++i)
    if (areas[i].state == PENDING) ++n;
  spinlock_release_irqrestore(&area_lock, f);
  return n;
}
static void *build(struct area *a) {
  uint64_t base = VMALLOC_BASE + (a->first + a->guard) * OS_PAGE_SIZE,
           mapped = 0;
  for (; mapped < a->pages; ++mapped) {
    uint64_t phys = a->io ? a->phys + mapped * OS_PAGE_SIZE : pmm_alloc_page();
    if (phys == PMM_ALLOC_FAILED) break;
    uint64_t flags = VMM_WRITABLE | VMM_NX;
    if (a->io) flags |= a->cache == IO_CACHE_UC ? VMM_UC : VMM_PAT;
    if (!vmm_map(base + mapped * OS_PAGE_SIZE, phys, flags)) {
      if (!a->io) pmm_free_page(phys);
      break;
    }
  }
  if (mapped != a->pages) {
    /// \brief Unpublished mapping: no remote CPU can have used its data.
    unmap_pages(a, mapped);
    discard(a);
    return NULL;
  }
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  a->state = LIVE;
  spinlock_release_irqrestore(&area_lock, f);
  return (void *)(uintptr_t)a->result;
}
static void *alloc(uint64_t size, uint64_t guard) {
  vmalloc_reap();
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  struct area *a = reserve(size, guard, false, 0, 0);
  spinlock_release_irqrestore(&area_lock, f);
  return a ? build(a) : NULL;
}
void *vmalloc(uint64_t size) { return alloc(size, 0); }
void *vmalloc_guarded(uint64_t size) { return alloc(size, 1); }
static void release(void *ptr, bool io) {
  if (!ptr) return;
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  struct area *a = NULL;
  for (unsigned i = 0; i < AREA_COUNT; ++i)
    if (areas[i].state == LIVE && areas[i].result == (uint64_t)(uintptr_t)ptr) {
      a = &areas[i];
      break;
    }
  if (!a || a->io != (unsigned)io) panic("vmalloc: invalid release");
  if (--a->refs == 0) a->state = PENDING;
  spinlock_release_irqrestore(&area_lock, f);
  vmalloc_reap();
}
void vfree(void *ptr) { release(ptr, false); }
void iounmap(void *ptr) { release(ptr, true); }
void *ioremap(uint64_t phys, uint64_t size, enum io_cache_type type) {
  if (!size || (unsigned)type > IO_CACHE_WC ||
      (type == IO_CACHE_WC && !cpu_pat_enabled()))
    return NULL;
  if (phys >= (1ULL << 52) || size > (1ULL << 52) - phys) return NULL;
  if (!irq_on() && smp_cpus_online() > 1) return NULL;
  uint64_t offset = phys & (OS_PAGE_SIZE - 1), base = phys - offset;
  if (size > VMALLOC_SIZE - offset) return NULL;
  uint64_t span = (size + offset + OS_PAGE_SIZE - 1) & ~(OS_PAGE_SIZE - 1);
  /// \brief Includes reserved RAM such as the kernel and boot page tables.
  if (pmm_range_is_ram(base, base + span)) return NULL;
  vmalloc_reap();
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  for (unsigned i = 0; i < AREA_COUNT; ++i) {
    struct area *a = &areas[i];
    if (!a->state || !a->io || base >= a->phys + a->pages * OS_PAGE_SIZE ||
        a->phys >= base + span)
      continue;
    if (a->state == LIVE && a->phys == base && a->size == size + offset &&
        a->cache == (unsigned)type &&
        (a->result & (OS_PAGE_SIZE - 1)) == offset && a->refs != UINT32_MAX) {
      ++a->refs;
      void *result = (void *)(uintptr_t)a->result;
      spinlock_release_irqrestore(&area_lock, f);
      return result;
    }
    spinlock_release_irqrestore(&area_lock, f);
    return NULL;
  }
  struct area *a = reserve(size + offset, 0, true, base, type);
  spinlock_release_irqrestore(&area_lock, f);
  if (!a) return NULL;
  a->result += offset; ///< \brief BUILDING: final pointer is set before publication
  for (uint64_t i = 0; i < span; i += OS_PAGE_SIZE) {
    if (!vmm_remove_boot_alias(base + i)) {
      discard(a);
      return NULL;
    }
  }
  __asm__ volatile("wbinvd" ::: "memory");
  void *mapped = build(a);
  if (!mapped) return NULL;
  return mapped;
}

void vfree_unpublished(void *ptr) {
  if (!ptr) return;
  uint64_t f = spinlock_acquire_irqsave(&area_lock);
  struct area *a = NULL;
  for (unsigned i = 0; i < AREA_COUNT; ++i)
    if (areas[i].state == LIVE && areas[i].result == (uint64_t)(uintptr_t)ptr) {
      a = &areas[i];
      break;
    }
  if (!a || a->io || a->refs != 1)
    panic("vmalloc: invalid unpublished release");
  a->state = REAPING;
  spinlock_release_irqrestore(&area_lock, f);
  unmap_pages(a, a->pages);
  discard(a);
}
