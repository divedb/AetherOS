#ifndef KERNEL_MM_PMM_INTERNAL_H
#define KERNEL_MM_PMM_INTERNAL_H

#include "mm/pmm.h"

/// \brief Bootstrap bitmap and runtime buddy meet only at this private boundary.
///
/// \return Result of type bool.
bool pmm_buddy_ready(void);
uint64_t pmm_buddy_alloc(unsigned order, unsigned alloc_flags);
void pmm_buddy_put(uint64_t phys, unsigned expected_order);
uint64_t pmm_buddy_free_count(void);
#define PMM_ANY_ORDER UINT32_MAX

#endif
