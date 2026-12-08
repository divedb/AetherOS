#include <stddef.h>

#include <asm/cpu.h>
#include <aether/dma-mapping.h>
#include <aether/slab.h>
#include <aether/pmm.h>
#include <aether/vmalloc.h>
#include <asm/vmm.h>
#include <aether/ktest/ktest.h>

/// \brief Probe a guard deliberately; the kernel exception-table fixup proves the
/// hardware fault, without pretending arbitrary kernel overflow is recoverable.
///
/// \param addr Address to check or access.
/// \return Result of type bool.
static bool guard_fault(void *addr) {
  int fault = 0;
  __asm__ volatile(
      "1: movb $0, (%1)\n jmp 3f\n2: mov $1, %0\n3:\n"
      ".pushsection .extable,\"a\"\n.quad 1b, 2b\n.popsection\n"
      : "+r"(fault)
      : "r"(addr)
      : "memory");
  return fault != 0;
}
void test_allocators_run(void) {
  ktest_suite("allocators");
  uint64_t before = pmm_free_pages();
  struct kmem_cache *c = kmem_cache_create("test-96", 96);
  KTEST_ASSERT(c != NULL);
  if (!c) return;
  void *objects[96];
  for (unsigned i = 0; i < 96; ++i) {
    objects[i] = kmem_cache_alloc(c);
    KTEST_ASSERT(objects[i] != NULL);
    if (!objects[i]) continue;
    KTEST_ASSERT(((uintptr_t)objects[i] & 15) == 0);
    for (unsigned j = 0; j < 96; ++j) ((uint8_t *)objects[i])[j] = i;
  }
  KTEST_ASSERT(!kmem_cache_destroy(c));
  for (unsigned i = 0; i < 96; ++i)
    if (objects[i]) {
      for (unsigned j = 0; j < 96; ++j)
        KTEST_ASSERT(((uint8_t *)objects[i])[j] == i);
      kmem_cache_free(c, objects[i]);
    }
  struct kmem_cache_stats stats;
  KTEST_ASSERT(kmem_cache_get_stats(c, &stats));
  KTEST_ASSERT(stats.live_objects == 0);
  KTEST_ASSERT(stats.refills > 0 && stats.drains > 0);
  kmem_cache_shrink(c);
  KTEST_ASSERT(kmem_cache_get_stats(c, &stats));
  KTEST_ASSERT(stats.slab_pages == 0);
  KTEST_ASSERT(pmm_free_pages() == before);
  KTEST_ASSERT(kmem_cache_destroy(c));
  for (uint64_t size = 1; size <= 8192; size *= 2) {
    uint8_t *p = kzalloc(size);
    KTEST_ASSERT(p != NULL);
    if (p) {
      KTEST_ASSERT(((uintptr_t)p & 15) == 0);
      for (uint64_t i = 0; i < size; ++i) KTEST_ASSERT(p[i] == 0);
      kfree(p);
    }
  }
  KTEST_ASSERT(kmalloc(UINT64_MAX) == NULL);
  KTEST_ASSERT(kmem_cache_create("overflow", UINT64_MAX) == NULL);

  uint64_t flags;
  __asm__ volatile("pushfq; pop %0; sti" : "=r"(flags)::"memory");
  vmalloc_reap();
  /// \brief Warm page tables; VMM retains intermediate tables by design.
  void *warm = vmalloc_guarded(3 * OS_PAGE_SIZE);
  KTEST_ASSERT(warm != NULL);
  vfree(warm);
  before = pmm_free_pages();
  uint64_t space = vmm_space_create();
  KTEST_ASSERT(space != 0);
  uint8_t *p = vmalloc_guarded(3 * OS_PAGE_SIZE);
  KTEST_ASSERT(p != NULL);
  if (p) {
    uint64_t raw, phys[3];
    KTEST_ASSERT(!vmm_pte_peek((uintptr_t)p - OS_PAGE_SIZE, &raw));
    KTEST_ASSERT(!vmm_pte_peek((uintptr_t)p + 3 * OS_PAGE_SIZE, &raw));
    KTEST_ASSERT(guard_fault(p - 1));
    KTEST_ASSERT(guard_fault(p + 3 * OS_PAGE_SIZE));
    for (unsigned i = 0; i < 3; ++i) {
      KTEST_ASSERT(vmm_virt_to_phys((uintptr_t)p + i * OS_PAGE_SIZE, &phys[i]));
      KTEST_ASSERT(vmm_pte_peek((uintptr_t)p + i * OS_PAGE_SIZE, &raw));
      KTEST_ASSERT((raw & (VMM_NX | VMM_WRITABLE | VMM_USER)) ==
                   (VMM_NX | VMM_WRITABLE));
      if (space)
        KTEST_ASSERT(
            vmm_space_pte_peek(space, (uintptr_t)p + i * OS_PAGE_SIZE, &raw));
      p[i * OS_PAGE_SIZE] = i + 1;
    }
    KTEST_ASSERT(phys[0] != phys[1] && phys[1] != phys[2] &&
                 phys[0] != phys[2]);
    for (unsigned i = 0; i < 3; ++i) KTEST_ASSERT(p[i * OS_PAGE_SIZE] == i + 1);
    __asm__ volatile("cli" ::: "memory");
    vfree(p);
    KTEST_ASSERT(vmalloc_pending() > 0);
    KTEST_ASSERT(vmm_pte_peek((uintptr_t)p, &raw));
    __asm__ volatile("sti" ::: "memory");
    vmalloc_reap();
    KTEST_ASSERT(!vmm_pte_peek((uintptr_t)p, &raw));
  }
  if (space) vmm_space_destroy(space);
  KTEST_ASSERT(pmm_free_pages() == before);
  KTEST_ASSERT(vmalloc(0) == NULL && vmalloc(UINT64_MAX) == NULL);
  KTEST_ASSERT(vmalloc_guarded(VMALLOC_SIZE) == NULL);

  uint64_t dma = dma_alloc_pages(2, UINT32_MAX);
  KTEST_ASSERT(dma != PMM_ALLOC_FAILED);
  if (dma != PMM_ALLOC_FAILED) {
    KTEST_ASSERT(dma + 4 * OS_PAGE_SIZE <= PMM_DMA32_LIMIT);
    uint64_t *bytes = (void *)(uintptr_t)(vmm_direct_map_base() + dma);
    for (unsigned i = 0; i < 4 * OS_PAGE_SIZE / sizeof(*bytes); ++i)
      KTEST_ASSERT(bytes[i] == 0);
    KTEST_ASSERT(ioremap(dma, OS_PAGE_SIZE, IO_CACHE_UC) == NULL);
    dma_free_pages(dma, 2);
  }
  KTEST_ASSERT(dma_alloc_pages(0, 0xffff) == PMM_ALLOC_FAILED);
  KTEST_ASSERT(ioremap(UINT64_MAX, 4096, IO_CACHE_UC) == NULL);
  /// \brief Synthetic MMIO: inspect PTE/cache policy only, never access hardware.
  uint64_t mmio = OS_EARLY_DIRECT_MAP_SIZE - 2 * OS_PAGE_SIZE;
  if (!pmm_range_is_ram(mmio, OS_EARLY_DIRECT_MAP_SIZE)) {
    void *io = ioremap(mmio + 3, 5000, IO_CACHE_UC);
    KTEST_ASSERT(io != NULL);
    if (io) {
      uint64_t raw, phys;
      KTEST_ASSERT(((uintptr_t)io & 4095) == 3);
      KTEST_ASSERT(vmm_pte_peek((uintptr_t)io, &raw));
      KTEST_ASSERT((raw & (VMM_UC | VMM_NX | VMM_PAT)) == (VMM_UC | VMM_NX));
      KTEST_ASSERT(!vmm_virt_to_phys(vmm_direct_map_base() + mmio, &phys));
      KTEST_ASSERT(!vmm_virt_to_phys(mmio, &phys));
      KTEST_ASSERT(ioremap(mmio + 3, 5000, IO_CACHE_UC) == io);
      KTEST_ASSERT(ioremap(mmio, 4096, IO_CACHE_WC) == NULL);
      iounmap(io);
      KTEST_ASSERT(vmm_pte_peek((uintptr_t)io, &raw));
      iounmap(io);
      KTEST_ASSERT(!vmm_pte_peek((uintptr_t)io, &raw));
      if (cpu_pat_enabled()) {
        io = ioremap(mmio, 4096, IO_CACHE_WC);
        KTEST_ASSERT(io != NULL);
        if (io) {
          KTEST_ASSERT(vmm_pte_peek((uintptr_t)io, &raw));
          KTEST_ASSERT((raw & (VMM_PAT | VMM_UC)) == VMM_PAT);
          iounmap(io);
        }
      }
    }
  }
  __asm__ volatile("push %0; popfq" ::"r"(flags) : "memory", "cc");
}
