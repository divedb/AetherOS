# alloc_early_mapped_pages(3)

## NAME

alloc_early_mapped_pages — allocate zeroed pages reachable via the early
page tables

## SYNOPSIS

```c
#include "loader.h"

void *alloc_early_mapped_pages(struct efi_system_table *st, uint64_t pages);
```

Declared in `arch/x86/boot/efi/loader.h`, defined in
`arch/x86/boot/efi/platform.c`.

## DESCRIPTION

`alloc_early_mapped_pages` allocates `pages` contiguous, page-aligned
physical pages from UEFI boot services and returns them zeroed. It wraps
`AllocatePages` with the `AllocateMaxAddress` placement policy and the
`EfiLoaderData` memory type.

The maximum address passed to UEFI is
`OS_EARLY_DIRECT_MAP_SIZE - OS_PAGE_SIZE` (64 GiB − 4 KiB). This guarantees
the returned range lies inside the region covered by the page tables the
loader builds in `efi_main` before loading the kernel: the identity map
(virtual 0 → physical 0) and the direct map (`0xffff800000000000` →
physical 0), each spanning 64 GiB. Memory allocated this way therefore
remains reachable after the loader exits boot services and switches CR3 to
the kernel's PML4 — without this ceiling, UEFI could place the allocation
above 64 GiB on high-memory machines, out of reach of the early mappings.

The function may only be called while UEFI boot services are active, i.e.
before `ExitBootServices`.

Pages are allocated with the `EfiLoaderData` memory type on purpose:
`pmm_init` deliberately never reclaims `EfiLoaderData` ranges, which keeps
the kernel's live page tables, `boot_info`, and the UEFI memory map from
being handed back out by the page allocator. The trade-off is that memory
obtained through this function is never freed — it stays reserved for the
lifetime of the system.

Typical users:

- `alloc_page_table` — every level of the kernel's boot page tables
  (PML4, PDPT, PD, PT)
- `efi_main` — the `os_boot_info` structure handed to the kernel
- `get_final_memory_map_and_exit` — the buffer receiving the final UEFI
  memory map

## RETURN VALUE

Pointer to the first allocated page. Under the identity map active at
load time this is both the physical address and a directly dereferenceable
pointer.

The function never returns `NULL`: on allocation failure it calls
`die(st, "AllocatePages below early direct-map limit failed")` and halts
the machine.

## ERRORS

No error codes are returned. A failed `AllocatePages` (out of memory below
the ceiling, or invalid arguments) is fatal — the loader prints the
diagnostic above and halts.

## NOTES

`pages` must be nonzero; requesting zero pages is meaningless and UEFI
returns an error, which is fatal here. There is no corresponding free
function — freeing is neither needed (allocations live until the kernel
takes over) nor possible after `ExitBootServices`.

## SEE ALSO

`alloc_page_table`, `get_final_memory_map_and_exit`, `efi_main`,
`pmm_init`, UEFI Specification 2.11 §7.2 (`AllocatePages`) and §7.4
(`ExitBootServices`)
