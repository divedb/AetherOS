#include "mm/heap.h"

#include <stddef.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "core/panic.h"
#include "core/spinlock.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define CACHE_LIMIT 32U
#define MAG_SIZE 16U
#define MAG_BATCH 8U
#define OBJ_USED 0xa110ca7e11223344ULL
#define OBJ_CACHED 0xca4ced0011223344ULL
#define OBJ_FREE 0xfee1000011223344ULL
#define OBJ_LARGE 0x1a49e00011223344ULL
#define SLAB_MAGIC 0x51ab51ab11223344ULL
struct slab;
struct obj_header {
  uint64_t magic;
  union {
    struct slab *slab;
    uint64_t order;
  } owner;
};
struct slab {
  uint64_t magic;
  struct kmem_cache *cache;
  struct slab *next;
  void *free;
  unsigned outside; ///< \brief allocated or held by a magazine
};
struct magazine {
  spinlock_t lock;
  unsigned count;
  void *objects[MAG_SIZE];
};
struct kmem_cache {
  bool used, builtin;
  char name[32];
  uint64_t size, stride, offset;
  unsigned order, capacity;
  spinlock_t lock;
  struct slab *slabs;
  struct magazine cpu[MAX_CPUS];
  uint64_t live, pages, refills, drains;
};
static struct kmem_cache caches[CACHE_LIMIT];
static struct kmem_cache *classes[8];
static spinlock_t registry_lock;
static bool percpu;

static struct obj_header *header(void *p) { return (struct obj_header *)p - 1; }
static uint64_t align16(uint64_t x) { return (x + 15U) & ~15ULL; }
static struct magazine *mag_lock(struct kmem_cache *c, uint64_t *f) {
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(*f)::"memory");
  unsigned cpu = lapic_id();
  if (cpu >= MAX_CPUS) panic("slab: CPU out of range");
  struct magazine *m = &c->cpu[cpu];
  spinlock_acquire(&m->lock);
  return m;
}
struct kmem_cache *kmem_cache_create(const char *name, uint64_t size) {
  if (!size || size > 8192) return NULL;
  uint64_t f = spinlock_acquire_irqsave(&registry_lock);
  struct kmem_cache *c = NULL;
  for (unsigned i = 0; i < CACHE_LIMIT; ++i)
    if (!caches[i].used) {
      c = &caches[i];
      break;
    }
  if (c) {
    memset(c, 0, sizeof(*c));
    c->size = size;
    c->stride = align16(size + sizeof(struct obj_header));
    c->offset = align16(sizeof(struct slab));
    while (((OS_PAGE_SIZE << c->order) - c->offset) / c->stride < 8U)
      ++c->order;
    c->capacity = ((OS_PAGE_SIZE << c->order) - c->offset) / c->stride;
    unsigned n = 0;
    if (name)
      for (; n + 1 < sizeof(c->name) && name[n]; ++n) c->name[n] = name[n];
    c->used = true;
  }
  spinlock_release_irqrestore(&registry_lock, f);
  return c;
}
/// \brief Cache lock held; never calls the VMM or heap recursively.
///
/// \param c C.
/// \return Result of type void *.
static void *central_get(struct kmem_cache *c) {
  struct slab *s = c->slabs;
  while (s && !s->free) s = s->next;
  if (!s) {
    uint64_t phys = pmm_alloc_pages(c->order, PMM_ATOMIC);
    if (phys == PMM_ALLOC_FAILED) return NULL;
    s = (void *)(uintptr_t)(vmm_direct_map_base() + phys);
    s->magic = SLAB_MAGIC;
    s->cache = c;
    s->next = c->slabs;
    s->free = NULL;
    s->outside = 0;
    for (unsigned i = c->capacity; i > 0; --i) {
      struct obj_header *h =
          (void *)((uint8_t *)s + c->offset + (i - 1U) * c->stride);
      h->magic = OBJ_FREE;
      h->owner.slab = s;
      void *p = h + 1;
      *(void **)p = s->free;
      s->free = p;
    }
    c->slabs = s;
    c->pages += 1ULL << c->order;
  }
  void *p = s->free;
  s->free = *(void **)p;
  ++s->outside;
  header(p)->magic = OBJ_CACHED;
  return p;
}
static void central_put(void *p) {
  struct obj_header *h = header(p);
  struct slab *s = h->owner.slab;
  if (h->magic != OBJ_CACHED || !s->outside) panic("slab: corrupt free list");
  h->magic = OBJ_FREE;
  *(void **)p = s->free;
  s->free = p;
  --s->outside;
}
static void drain(struct kmem_cache *c, struct magazine *m, unsigned n) {
  if (!m->count) return;
  spinlock_acquire(&c->lock);
  while (n-- && m->count) central_put(m->objects[--m->count]);
  ++c->drains;
  spinlock_release(&c->lock);
}
void *kmem_cache_alloc(struct kmem_cache *c) {
  if (!c || !c->used) return NULL;
  void *p;
  if (__atomic_load_n(&percpu, __ATOMIC_ACQUIRE)) {
    uint64_t f;
    struct magazine *m = mag_lock(c, &f);
    if (!m->count) {
      spinlock_acquire(&c->lock);
      for (unsigned i = 0; i < MAG_BATCH; ++i) {
        void *q = central_get(c);
        if (!q) break;
        m->objects[m->count++] = q;
      }
      if (m->count) ++c->refills;
      spinlock_release(&c->lock);
    }
    p = m->count ? m->objects[--m->count] : NULL;
    if (p) {
      header(p)->magic = OBJ_USED;
      __atomic_fetch_add(&c->live, 1U, __ATOMIC_RELAXED);
    }
    spinlock_release_irqrestore(&m->lock, f);
  } else {
    uint64_t f = spinlock_acquire_irqsave(&c->lock);
    p = central_get(c);
    if (p) {
      header(p)->magic = OBJ_USED;
      __atomic_fetch_add(&c->live, 1U, __ATOMIC_RELAXED);
    }
    spinlock_release_irqrestore(&c->lock, f);
  }
  return p;
}
void kmem_cache_free(struct kmem_cache *c, void *p) {
  if (!p) return;
  struct obj_header *h = header(p);
  uint64_t expected = OBJ_USED;
  if (!__atomic_compare_exchange_n(&h->magic, &expected, OBJ_CACHED, false,
                                   __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    panic("slab: invalid or duplicate free");
  struct slab *s = h->owner.slab;
  if (!c || !c->used || s->magic != SLAB_MAGIC || s->cache != c)
    panic("slab: wrong cache");
  __atomic_fetch_sub(&c->live, 1U, __ATOMIC_RELAXED);
  if (__atomic_load_n(&percpu, __ATOMIC_ACQUIRE)) {
    uint64_t f;
    struct magazine *m = mag_lock(c, &f);
    if (m->count == MAG_SIZE) drain(c, m, MAG_BATCH);
    m->objects[m->count++] = p;
    spinlock_release_irqrestore(&m->lock, f);
  } else {
    uint64_t f = spinlock_acquire_irqsave(&c->lock);
    central_put(p);
    spinlock_release_irqrestore(&c->lock, f);
  }
}
void kmem_cache_shrink(struct kmem_cache *c) {
  if (!c || !c->used) return;
  for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
    struct magazine *m = &c->cpu[cpu];
    uint64_t f = spinlock_acquire_irqsave(&m->lock);
    drain(c, m, MAG_SIZE);
    spinlock_release_irqrestore(&m->lock, f);
  }
  uint64_t f = spinlock_acquire_irqsave(&c->lock);
  struct slab **link = &c->slabs;
  while (*link) {
    struct slab *s = *link;
    if (s->outside) {
      link = &s->next;
      continue;
    }
    *link = s->next;
    s->magic = 0;
    c->pages -= 1ULL << c->order;
    pmm_free_contig((uint64_t)(uintptr_t)s - vmm_direct_map_base(), c->order);
  }
  spinlock_release_irqrestore(&c->lock, f);
}
bool kmem_cache_destroy(struct kmem_cache *c) {
  if (!c || !c->used || c->builtin ||
      __atomic_load_n(&c->live, __ATOMIC_RELAXED))
    return false;
  kmem_cache_shrink(c);
  uint64_t f = spinlock_acquire_irqsave(&registry_lock);
  c->used = false;
  spinlock_release_irqrestore(&registry_lock, f);
  return true;
}
bool kmem_cache_get_stats(struct kmem_cache *c, struct kmem_cache_stats *out) {
  if (!c || !c->used || !out) return false;
  uint64_t f = spinlock_acquire_irqsave(&c->lock);
  out->live_objects = __atomic_load_n(&c->live, __ATOMIC_RELAXED);
  out->slab_pages = c->pages;
  out->refills = c->refills;
  out->drains = c->drains;
  spinlock_release_irqrestore(&c->lock, f);
  return true;
}
void heap_init(void) {
  for (unsigned i = 0; i < 8; ++i) {
    classes[i] = kmem_cache_create("kmalloc", 32U << i);
    if (!classes[i]) panic("slab: cache initialization failed");
    classes[i]->builtin = true;
  }
}
void heap_enable_percpu(void) {
  __atomic_store_n(&percpu, true, __ATOMIC_RELEASE);
}
void *kmalloc(uint64_t size) {
  if (!size ||
      size > (OS_PAGE_SIZE << PMM_MAX_ORDER) - sizeof(struct obj_header))
    return NULL;
  for (unsigned i = 0; i < 8; ++i)
    if (size <= (32U << i)) return kmem_cache_alloc(classes[i]);
  unsigned order = 0;
  while ((OS_PAGE_SIZE << order) < size + sizeof(struct obj_header)) ++order;
  uint64_t phys = pmm_alloc_pages(order, PMM_ATOMIC);
  if (phys == PMM_ALLOC_FAILED) return NULL;
  struct obj_header *h = (void *)(uintptr_t)(vmm_direct_map_base() + phys);
  h->magic = OBJ_LARGE;
  h->owner.order = order;
  return h + 1;
}
void *kzalloc(uint64_t size) {
  void *p = kmalloc(size);
  if (p) memset(p, 0, size);
  return p;
}
void kfree(void *p) {
  if (!p) return;
  struct obj_header *h = header(p);
  if (h->magic == OBJ_LARGE) {
    unsigned order = h->owner.order;
    h->magic = OBJ_FREE;
    pmm_free_contig((uint64_t)(uintptr_t)h - vmm_direct_map_base(), order);
  } else if (h->magic == OBJ_USED) {
    kmem_cache_free(h->owner.slab->cache, p);
  } else
    panic("heap: invalid free");
}
