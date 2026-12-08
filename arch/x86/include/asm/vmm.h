#ifndef KERNEL_MEM_VMM_H
#define KERNEL_MEM_VMM_H

#include <stdbool.h>
#include <stdint.h>

#include "os/bootinfo.h"

/// \brief Flags for vmm_map / vmm_protect (raw PTE bits, PAGE_PRESENT always set).
#define VMM_WRITABLE 0x002ULL
#define VMM_USER     0x004ULL
#define VMM_UC       0x018ULL ///< \brief PAT index 3: uncacheable
#define VMM_PAT      0x080ULL ///< \brief 4-KiB PTE PAT index 4: write combining
/// \brief Execute-disable. Only meaningful once EFER.NXE is set (cpu_enable_protections).
/// Valid on a leaf PTE only: on an intermediate entry it disables execution for
/// the entire subtree, and user code and data share page tables.
#define VMM_NX       (1ULL << 63U)

void vmm_init(const struct os_boot_info *boot_info);

/// \brief Mark the direct map non-executable. Call after vmm_init, once EFER.NXE is on.
///
/// \return No value.
void vmm_harden_direct_map(void);
/// \brief Remove identity/direct aliases of one MMIO page, splitting 2-MiB leaves.
///
/// \param phys Physical address.
/// \return Result of type bool.
bool vmm_remove_boot_alias(uint64_t phys);

/// \brief Read back the raw page-table entry mapping `virt`, to check what reached the
/// hardware. _pte for 4 KiB leaves, _pde for large-page mappings (direct map).
///
/// \param virt Virtual address.
/// \param out Output storage for the result.
/// \return Result of type bool.
bool vmm_pte_peek(uint64_t virt, uint64_t *out);
bool vmm_pde_peek(uint64_t virt, uint64_t *out);
/// \brief Same as vmm_pte_peek, but against an explicit (not installed) space.
///
/// \param pml4_phys Physical address of the PML4 table.
/// \param virt Virtual address.
/// \param out Output storage for the result.
/// \return Result of type bool.
bool vmm_space_pte_peek(uint64_t pml4_phys, uint64_t virt, uint64_t *out);
/// \brief Unmap one page in an explicit address space.  No TLB flush of any
/// kind: correct for spaces that are not loaded on any CPU, and for the
/// user half of the loaded space when the caller follows up with
/// vmm_invlpg (only the loading CPU can hold those translations while
/// processes stay single-threaded).
bool vmm_space_unmap(uint64_t pml4_phys, uint64_t virt);
/// \brief Rewrite one page's flags in an explicit address space; same
/// no-flush contract as vmm_space_unmap.
bool vmm_space_protect(uint64_t pml4_phys, uint64_t virt, uint64_t flags);
/// \brief Invalidate one local TLB entry (invlpg).  For user-half updates on
/// the currently loaded space.
void vmm_invlpg(uint64_t virt);
bool vmm_virt_to_phys(uint64_t virtual_address, uint64_t *physical_address);
uint64_t vmm_direct_map_base(void);
uint64_t vmm_pml4_phys(void);
uint64_t vmm_current_cr3(void);
bool vmm_map(uint64_t virt, uint64_t phys, uint64_t flags);
bool vmm_unmap(uint64_t virt);
bool vmm_protect(uint64_t virt, uint64_t flags);

/// \brief Per-process address space API.
///
/// \return Result of type uint64_t.
uint64_t vmm_space_create(void);
void     vmm_space_destroy(uint64_t pml4_phys);
bool     vmm_space_map(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags);
void     vmm_space_switch(uint64_t pml4_phys);

#endif

