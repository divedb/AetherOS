#ifndef _AETHER_DMA_MAPPING_H
#define _AETHER_DMA_MAPPING_H
#include <stdint.h>
/// \brief Coherent x86 direct-mapped RAM. Supports device masks >= 32 bits;
/// no IOMMU, streaming map/unmap, or bounce buffering. Returns PMM_ALLOC_FAILED.
///
/// \param order Base-two logarithm of the allocation size in pages.
/// \param mask Mask.
/// \return PMM_ALLOC_FAILED.
uint64_t dma_alloc_pages(unsigned order, uint64_t mask);
void dma_free_pages(uint64_t phys, unsigned order);
#endif
