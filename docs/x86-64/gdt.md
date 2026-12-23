# x86-64 GDT: initialization and the per-CPU design

How the GDT is built and loaded on each CPU, why every CPU needs its own
table instead of sharing one, and what role the GDT actually plays in long
mode address translation.

## Concepts

| Name | Full name        | Role                                                        |
| ---- | ---------------- | ----------------------------------------------------------- |
| GDT  | Global Descriptor Table | describes code/data segments and the TSS           |
| TSS  | Task State Segment      | in 64-bit mode: stacks for privilege transitions and IST |
| BSP  | Bootstrap Processor     | the CPU that runs the initial bring-up               |
| AP   | Application Processor   | every other CPU, woken by the BSP                      |
| GDTR | GDT Register            | per-CPU register holding the GDT base and limit      |
| TR   | Task Register           | per-CPU register: TSS selector + hidden descriptor cache |
| `ltr`| Load Task Register      | instruction that loads TR from a GDT descriptor      |

"Each CPU" here means each logical processor. GDTR and TR are per-CPU
registers: `lgdt`/`ltr` executed on one CPU never affect another.

## Entry points and call sites

`x86_64_gdt_init` (`arch/x86/kernel/gdt.c`) is a thin wrapper — the BSP
always takes slot 0:

```c
void x86_64_gdt_init(void) { x86_64_gdt_init_cpu(0); }
```

The real work is in `x86_64_gdt_init_cpu`. The split exists because of SMP:
the BSP goes through `x86_64_gdt_init` from `kernel_main`, while each AP
calls `x86_64_gdt_init_cpu(slot)` with its own slot in `ap_entry`
(`arch/x86/kernel/smpboot.c`).

## GDT layout

The GDT is a 2-D array, `gdt[MAX_CPUS][7]`: 7 qword entries per CPU.

| index | selector | contents                                        | per-CPU? |
| ----- | -------- | ----------------------------------------------- | -------- |
| 0     | 0x00     | null descriptor (required)                      | identical |
| 1     | 0x08     | kernel code (`GDT_KERNEL_CODE`, access 0x9a, L) | identical |
| 2     | 0x10     | kernel data (`GDT_KERNEL_DATA`, access 0x92)    | identical |
| 3–4   | 0x18     | TSS descriptor, patched by `gdt_install_tss`    | **differs** |
| 5     | 0x28     | user data, DPL=3 (access 0xf2; sel 0x2b RPL3)   | identical |
| 6     | 0x30     | user code64, DPL=3 (access 0xfa; sel 0x33 RPL3) | identical |

In long mode a TSS descriptor is a 16-byte *system* descriptor, so it
occupies two slots (`gdt[cpu][3]` and `gdt[cpu][4]`); every other entry is
8 bytes. `gdt_descriptor` packs base/limit/access/flags into the standard
descriptor bit layout; the TSS entry is built open-coded in
`gdt_install_tss` with access byte 0x89 (P=1, DPL=0, S=0, Type=9:
available 64-bit TSS).

## What x86_64_gdt_init_cpu(slot) does

1. **Bounds check.** `slot >= MAX_CPUS` panics instead of writing past the
   `gdt` array.
2. **Fills the table** per the layout above; slots 3/4 stay zero until
   `gdt_install_tss` writes them.
3. **Builds a GDTR** (`limit = 7*8-1 = 55`, `base = &gdt[slot]`) and calls
   `x86_64_gdt_load`.
4. **`x86_64_gdt_load`** (`arch/x86/kernel/gdt_load.asm`) executes
   `lgdt [rdi]`, reloads ds/es/fs/gs/ss with `0x10`, then reloads CS via a
   `retfq` far return — CS cannot be written with `mov`.

## Why one GDT per CPU

### The TSS descriptor can only point at one TSS

All GDT entries are identical except the TSS descriptor at index 3/4,
which must point at *that CPU's own* TSS. Each CPU keeps its own TSS in
`tss_pool[MAX_CPUS]` (`arch/x86/kernel/tss.c`), containing:

```c
struct tss64 {
    uint32_t reserved0;
    uint64_t rsp[3];   // rsp[0]: kernel stack on ring3->ring0 transition
    uint64_t reserved1;
    uint64_t ist[7];   // IST: dedicated stacks, e.g. #DF, NMI probe, #PF
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb;     // I/O permission bitmap offset
} __attribute__((packed));
```

- `rsp[0]` is the stack the CPU switches to when an interrupt, exception,
  or `int` crosses ring 3 → ring 0.
- The IST entries give specific exceptions their own stacks — here IST1 is
  the double-fault stack, IST2 the NMI watchdog probe, IST3 the
  page-fault stack for vmalloc guard pages.

If two CPUs shared one TSS, both would land on the *same* kernel stack the
moment they took an interrupt from user mode — stacks clobbering each
other, then a crash.

To be precise about the original code comment: a *single shared GDT* could
in theory hold several TSS descriptors at different indices, letting each
CPU `ltr` a different selector. The per-CPU GDT scheme was chosen because
it keeps the selector layout uniform — and there is a second reason not to
share even one descriptor: `ltr` marks a TSS descriptor **busy**, so two
CPUs executing `ltr` on the same descriptor is itself broken.

### The bug this fixed: APs never ran `ltr`

`lgdt` and `ltr` are independent operations:

```asm
lgdt [gdtr]      ; load GDT          -- GDTR only
mov  ax, 0x18    ; TSS selector
ltr  ax          ; load TSS          -- TR only
```

Loading a GDT does not load a TSS. Before this scheme existed, APs ran on
the trampoline's temporary 4-entry GDT with a null TR — `ltr` was never
executed on them at all (the full story is in the `ap_entry` comment in
`smpboot.c` and `docs/audit-2026-08-14.md`). An AP with no TSS can still
run ordinary ring-0 code, so the bug stayed latent: it only fires on the
first ring3→ring0 transition or IST use on that core — which in practice
meant the first timer tick once the APIC timer was armed.

## Why all GDTs keep an identical layout

A segment selector encodes `selector = (index << 3) | RPL` (with TI=0 for
the GDT). Because every CPU's GDT has the same layout, the selectors are
compile-time constants valid everywhere (`arch/x86/include/asm/gdt.h`):

```c
#define GDT_KERNEL_CODE  0x08U
#define GDT_KERNEL_DATA  0x10U
#define GDT_USER_DATA    0x2bU   // index 5, RPL=3
#define GDT_USER_CODE_64 0x33U   // index 6, RPL=3
```

Every CPU executes `ltr` with the **same** selector `0x18`, but each CPU's
GDTR points at its own table, so the selector resolves to a different TSS:

```text
CPU 0:  sel 0x18 → gdt[0][3/4] → tss_pool[0]
CPU 1:  sel 0x18 → gdt[1][3/4] → tss_pool[1]
CPU 2:  sel 0x18 → gdt[2][3/4] → tss_pool[2]
```

## SYSCALL and the STAR encoding

`SYSCALL`/`SYSRET` do not read the GDT at all — they take CS/SS from the
`IA32_STAR` MSR using a fixed hardware offset scheme:

| instruction | CS                          | SS                 |
| ----------- | --------------------------- | ------------------ |
| SYSCALL     | `STAR[47:32]`, RPL cleared  | base + 8, RPL 0    |
| SYSRET (64-bit) | `STAR[63:48] + 16`, RPL 3 | base + 8, RPL 3    |

The kernel programs it in `syscall_init` (`kernel/sys.c`):

```c
wrmsr(IA32_STAR, (0x0020ULL << 48U) | (0x0008ULL << 32U));
```

which yields SYSCALL CS=`0x08`/SS=`0x10` and SYSRET CS=`0x33`/SS=`0x2b` —
exactly this GDT's layout (that is *why* user data sits at index 5 and user
code at index 6). The identical layout means the same STAR value is valid
on every CPU; the MSR itself is still per-CPU, so `syscall_init` runs once
on the BSP and once in `ap_entry` for each AP.

Note that `SYSCALL` does **not** switch stacks through the TSS — the
syscall entry code does that itself.

## Per-CPU init sequence

BSP, from `kernel_main` (`init/main.c`):

```text
x86_64_gdt_init()        ; GDT slot 0 into GDTR
cpu_enable_protections() ; NX/SMEP/SMAP — EFER/CR4 are per-CPU
tss_init()               ; tss_pool[0], gdt_install_tss(0), ltr
syscall_init()           ; EFER.SCE, STAR, LSTAR, FMASK
x86_64_idt_init()
```

AP, from `ap_entry` (`arch/x86/kernel/smpboot.c`):

```text
x86_64_gdt_init_cpu(slot) ; GDT first — ltr writes into it
x86_64_idt_load()         ; IDTR is per-CPU, table is shared
tss_init_ap(slot)         ; own TSS: gdt_install_tss + ltr + LAPIC binding
syscall_init()            ; without it `syscall` on this core is #UD
cpu_enable_protections()
```

The ordering matters: `tss_init*` runs **after** the GDT load because
`gdt_install_tss` writes into the already-built table and `ltr` requires
the GDT to be loaded.

## Segmentation, paging, and when the GDT is actually consulted

Architecturally, translation runs segmentation before paging:

```text
logical address (seg:offset) → [segmentation] → linear address → [paging] → physical
```

In 64-bit long mode the CS/DS/ES/SS bases are forced to 0 and limits are
ignored, so for almost every access linear address = offset and
segmentation is an identity stage. The only segments still doing real work
are FS/GS, whose bases come from the `IA32_FS_BASE`/`IA32_GS_BASE` MSRs
(this is how per-CPU data works).

Just as important: the in-memory GDT is **not** consulted on every memory
access. It is read once per selector load:

- `mov ds, ax`, `retfq`: reads the descriptor from the GDT and caches it in
  the segment register's hidden descriptor cache; subsequent accesses use
  the cache, never touching the table.
- `ltr`: reads the 16-byte TSS descriptor into TR, once.
- Later IST stack switches read the TSS memory structure itself (via the
  base cached in TR), not the GDT.
- `syscall`/`sysret`: use the STAR MSR selectors directly without a GDT
  lookup — the entries merely have to exist and be correct so reloads stay
  valid.

## Summary

The design is: **one GDT per CPU, one TSS per CPU, identical layouts.**

- No CPU shares a TSS or a kernel transition stack.
- Fixed the latent bug where APs never executed `ltr`.
- Selectors stay compile-time constants on every CPU.
- One STAR value works on every CPU (though the MSR is still programmed
  per-CPU).
- Per-CPU resources stay isolated while the descriptor layout stays
  uniform — descriptor-load-time lookups consult the per-CPU table via the
  per-CPU GDTR, and per-access translation is paging alone.
