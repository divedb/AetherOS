#ifndef KERNEL_MEM_HEAP_H
#define KERNEL_MEM_HEAP_H
#include <stdbool.h>
#include <stdint.h>

struct kmem_cache;
struct kmem_cache_stats {
  uint64_t live_objects, slab_pages, refills, drains;
};
void heap_init(void);
void heap_enable_percpu(void); ///< \brief after LAPIC initialization
void *kmalloc(
    uint64_t size); ///< \brief 16-byte aligned, IRQ-safe, max 4 MiB minus header
void *kzalloc(uint64_t size);
void kfree(void *ptr);
struct kmem_cache *kmem_cache_create(const char *name, uint64_t size);
void *kmem_cache_alloc(struct kmem_cache *cache);
void kmem_cache_free(struct kmem_cache *cache, void *ptr);
void kmem_cache_shrink(struct kmem_cache *cache);
/// \brief Caller must quiesce users before destruction; false if live objects remain.
///
/// \param cache Cache.
/// \return Result of type bool.
bool kmem_cache_destroy(struct kmem_cache *cache);
bool kmem_cache_get_stats(struct kmem_cache *cache,
                          struct kmem_cache_stats *out);
#endif
