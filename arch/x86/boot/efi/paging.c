#include <aether/align.h>

#include "loader.h"

#define PAGE_LARGE 0x080ULL

#define PAGE_MASK 0x000ffffffffff000ULL
#define TWO_MIB (2ULL * 1024ULL * 1024ULL)

uint64_t* alloc_page_table(struct efi_system_table* st) {
  return alloc_early_mapped_pages(st, 1);
}

static uint64_t* page_table_next(struct efi_system_table* st, uint64_t* table,
                                 uint64_t index) {
  if ((table[index] & PAGE_PRESENT) == 0) {
    uint64_t* next = alloc_page_table(st);
    table[index] =
        ((uint64_t)(uintptr_t)next & PAGE_MASK) | PAGE_PRESENT | PAGE_WRITABLE;
  }

  return (uint64_t*)(uintptr_t)(table[index] & PAGE_MASK);
}

static void map_4k_page(struct efi_system_table* st, uint64_t* pml4,
                        uint64_t virt, uint64_t phys, uint64_t flags) {
  uint64_t pml4i = (virt >> 39U) & 0x1ffU;
  uint64_t pdpti = (virt >> 30U) & 0x1ffU;
  uint64_t pdi = (virt >> 21U) & 0x1ffU;
  uint64_t pti = (virt >> 12U) & 0x1ffU;

  uint64_t* pdpt = page_table_next(st, pml4, pml4i);
  uint64_t* pd = page_table_next(st, pdpt, pdpti);
  uint64_t* pt = page_table_next(st, pd, pdi);
  pt[pti] = (phys & PAGE_MASK) | flags | PAGE_PRESENT;
}

void map_4k_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags) {
  uint64_t pages = align_up(size, OS_PAGE_SIZE) / OS_PAGE_SIZE;
  for (uint64_t i = 0; i < pages; ++i) {
    map_4k_page(st, pml4, virt + i * OS_PAGE_SIZE, phys + i * OS_PAGE_SIZE,
                flags);
  }
}

static void map_2m_page(struct efi_system_table* st, uint64_t* pml4,
                        uint64_t virt, uint64_t phys, uint64_t flags) {
  uint64_t pml4i = (virt >> 39U) & 0x1ffU;
  uint64_t pdpti = (virt >> 30U) & 0x1ffU;
  uint64_t pdi = (virt >> 21U) & 0x1ffU;

  uint64_t* pdpt = page_table_next(st, pml4, pml4i);
  uint64_t* pd = page_table_next(st, pdpt, pdpti);
  pd[pdi] = (phys & PAGE_MASK) | flags | PAGE_PRESENT | PAGE_LARGE;
}

void map_2m_range(struct efi_system_table* st, uint64_t* pml4, uint64_t virt,
                  uint64_t phys, uint64_t size, uint64_t flags) {
  uint64_t pages = align_up(size, TWO_MIB) / TWO_MIB;
  for (uint64_t i = 0; i < pages; ++i) {
    map_2m_page(st, pml4, virt + i * TWO_MIB, phys + i * TWO_MIB, flags);
  }
}

void switch_page_table(uint64_t pml4_phys) {
  __asm__ volatile("mov %0, %%cr3" : : "r"(pml4_phys) : "memory");
}
