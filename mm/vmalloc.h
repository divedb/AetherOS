#ifndef KERNEL_MM_VMALLOC_H
#define KERNEL_MM_VMALLOC_H
#include <stdbool.h>
#include <stdint.h>

#define VMALLOC_BASE 0xffff900000000000ULL
#define VMALLOC_SIZE (1ULL << 30)
enum io_cache_type { IO_CACHE_UC, IO_CACHE_WC };
void *vmalloc(uint64_t size);
void *vmalloc_guarded(uint64_t size); ///< \brief one unmapped page on each side
void vfree(
    void *ptr); ///< \brief IRQ-off: queues; never reuses pages before shootdown
/// \brief Only for allocations never published to another CPU (e.g. failed spawn).
///
/// \param ptr Ptr.
/// \return No value.
void vfree_unpublished(void *ptr);
void vmalloc_reap(void); ///< \brief safe thread context, IRQs on
uint64_t vmalloc_pending(void);
void *ioremap(uint64_t phys, uint64_t size, enum io_cache_type type);
void iounmap(void *ptr); ///< \brief same deferred semantics as vfree
#endif
