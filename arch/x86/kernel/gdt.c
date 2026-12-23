#include <aether/panic.h>
#include <asm/cpu.h>
#include <asm/gdt.h>
#include <stdint.h>

/// \brief GDTR pseudo-descriptor for lgdt: 16-bit limit followed by 64-bit
///        base.
struct gdtr {
  uint16_t limit;
  uint64_t base;
} __attribute__((packed));

extern void x86_64_gdt_load(const struct gdtr* gdtr);

/// \brief One GDT per CPU. The entries are identical except for the TSS
///        descriptor at index 3/4, which must point at that CPU's own TSS -- a
///        single shared GDT can only ever describe one TSS, so every AP would
///        have had to share the BSP's (or run with none, which is what
///        happened: APs never executed ltr at all). Keeping the layout
///        identical means the selectors stay compile-time constants and
///        SYSCALL's STAR encoding is valid on every CPU.
static uint64_t gdt[MAX_CPUS][7];

/// \brief Packs base, limit, access and flags into an 8-byte segment descriptor
///        in the standard x86 layout:
///
///   bits  0-15  limit[15:0]
///   bits 16-39  base[23:0]
///   bits 40-47  access byte (P, DPL, S, Type)
///   bits 48-51  limit[19:16]
///   bits 52-55  flags (G, D/B, L, AVL)
///   bits 56-63  base[31:24]
///
/// \param base   32-bit base address of the segment.
/// \param limit  20-bit limit of the segment.
/// \param access 8-bit access byte.
/// \param flags  4-bit flags (G, D/B, L, AVL).
/// \return       64-bit segment descriptor.
static uint64_t gdt_descriptor(uint32_t base, uint32_t limit, uint8_t access,
                               uint8_t flags) {
  uint64_t descriptor = 0;
  descriptor |= (uint64_t)(limit & 0xffffU);
  descriptor |= (uint64_t)(base & 0xffffffU) << 16U;
  descriptor |= (uint64_t)access << 40U;
  descriptor |= (uint64_t)((limit >> 16U) & 0x0fU) << 48U;
  descriptor |= (uint64_t)(flags & 0x0fU) << 52U;
  descriptor |= (uint64_t)((base >> 24U) & 0xffU) << 56U;

  return descriptor;
}

uint16_t gdt_install_tss(uint32_t slot, void* tss, uint32_t tss_size) {
  if (slot >= MAX_CPUS) {
    panic("gdt: TSS slot out of range");
  }

  uint64_t base = (uint64_t)(uintptr_t)tss;
  uint64_t limit = (uint64_t)tss_size - 1U;

  // Lower 8 bytes of the 16-byte system descriptor. Access byte 0x89 is
  // P=1, DPL=0, S=0, Type=9: an available 64-bit TSS.
  gdt[slot][3] = (limit & 0xffffULL) | ((base & 0x00ffffffULL) << 16U) |
                 (0x89ULL << 40U) | (((limit >> 16U) & 0xfULL) << 48U) |
                 (((base >> 24U) & 0xffULL) << 56U);

  // Upper 8 bytes: base[63:32] in the low word, the rest is reserved zero.
  gdt[slot][4] = (base >> 32U) & 0xffffffffULL;

  // Selector for the TSS descriptor: index 3 << 3, RPL 0.
  return 0x18U;
}

/// \brief Builds and loads this CPU's GDT. Called on the BSP with slot 0 from
///        x86_64_gdt_init, and on each AP with its own slot from ap_entry. The
///        TSS descriptor (index 3/4) is left zero here; gdt_install_tss fills
///        it in before ltr runs.
///
/// \param slot CPU slot in gdt[MAX_CPUS][7].
void x86_64_gdt_init_cpu(uint32_t slot) {
  if (slot >= MAX_CPUS) {
    panic("gdt: CPU slot out of range");
  }

  gdt[slot][0] = 0;

  // Kernel code segment: ring 0, executable/readable, 64-bit (L flag set).
  gdt[slot][1] = gdt_descriptor(0, 0xfffff, 0x9a, 0x0a);

  // Kernel data segment: ring 0, writable.
  gdt[slot][2] = gdt_descriptor(0, 0xfffff, 0x92, 0x0c);

  // gdt[slot][3..4]: TSS descriptor, filled later by gdt_install_tss().

  // User data and code segments at DPL=3. Their order is fixed by the
  // SYSCALL/SYSRET selector encoding in STAR: user data at index 5,
  // user code64 at index 6.
  gdt[slot][5] = gdt_descriptor(0, 0xfffff, 0xf2, 0x0c);
  gdt[slot][6] = gdt_descriptor(0, 0xfffff, 0xfa, 0x0a);

  struct gdtr gdtr = {
      .limit = sizeof(gdt[slot]) - 1U,
      .base = (uint64_t)(uintptr_t)gdt[slot],
  };

  x86_64_gdt_load(&gdtr);
}

/// \brief BSP entry point: the bootstrap processor always takes slot 0. APs
///        call x86_64_gdt_init_cpu directly from ap_entry.
void x86_64_gdt_init(void) { x86_64_gdt_init_cpu(0); }
