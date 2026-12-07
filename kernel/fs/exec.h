#ifndef KERNEL_EXEC_ELF_H
#define KERNEL_EXEC_ELF_H

#include <stdbool.h>
#include <stdint.h>

struct mm;
struct vfs_node;

typedef struct {
    uint64_t entry;    /* user-mode entry point (RIP) */
    uint64_t user_sp;  /* initial user stack pointer (RSP) */
    uint64_t cr3;      /* PML4 physical address (mm->pgd, kept for tests) */
    struct mm *mm;     /* owning address-space handle; drop with mm_put() */
    uint64_t pages;    /* eagerly mapped data+stack pages (resident seed) */
} elf_load_result_t;

/* Load an ELF64 executable image into a fresh VMA-driven address space.
   Segments and the stack are eagerly mapped (Phase 3 mechanics unchanged);
   the VMA list and the heap break origin are recorded so mmap/brk/fault
   policy has something to consult.  Returns true on success and fills *out;
   false on any validation or OOM error (everything is unwound). */
bool elf_load(const void *image, uint64_t size, elf_load_result_t *out);

/* Demand-paged exec: build the address space from the node's file through
   the page cache.  Reads only the ELF header and program headers — every
   PT_LOAD becomes a file-backed VMA whose pages fault in from the cache
   (bss past EOF reads as holes, i.e. zeros).  The stack VMA and break
   origin match elf_load.  Thread context: takes the VFS mutex for the
   header reads.  Returns true on success; false on validation or
   allocation failure, with everything unwound. */
bool elf_load_node(struct vfs_node *node, elf_load_result_t *out);

#endif
