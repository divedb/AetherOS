#include <aether/dma-mapping.h>

#include <aether/string.h>
#include <aether/pmm.h>
#include <asm/vmm.h>
uint64_t dma_alloc_pages(unsigned order, uint64_t mask) {
  if (mask < UINT32_MAX || order > PMM_MAX_ORDER) return PMM_ALLOC_FAILED;
  unsigned flags = PMM_ATOMIC | (mask == UINT64_MAX ? 0 : PMM_DMA32);
  uint64_t phys = pmm_alloc_pages(order, flags);
  if (phys == PMM_ALLOC_FAILED) return phys;
  uint64_t size = OS_PAGE_SIZE << order;
  if (phys > mask || size - 1 > mask - phys) {
    pmm_free_contig(phys, order);
    return PMM_ALLOC_FAILED;
  }
  memset((void *)(uintptr_t)(vmm_direct_map_base() + phys), 0, size);
  return phys;
}
void dma_free_pages(uint64_t phys, unsigned order) {
  pmm_free_contig(phys, order);
}
