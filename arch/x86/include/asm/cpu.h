#ifndef KERNEL_ARCH_X86_64_CPU_H
#define KERNEL_ARCH_X86_64_CPU_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Per-CPU data block. The address of cpu_local_data[lapic_id] is stored in
/// IA32_KERNEL_GS_BASE. The syscall entry stub uses swapgs to access it.
/// Layout is ABI: syscall_entry.asm accesses offsets 0 and 8 directly.
struct cpu_local {
    uint64_t kernel_rsp;   ///< \brief offset 0: kernel stack top for current user thread
    uint64_t user_rsp;     ///< \brief offset 8: user RSP saved on syscall entry
};

#define MAX_CPUS 64

extern struct cpu_local cpu_local_data[MAX_CPUS];

/// \brief Called once per CPU (BSP in sched_init, APs in sched_ap_enter).
/// Writes IA32_KERNEL_GS_BASE to point at cpu_local_data[lapic_id].
///
/// \param lapic_id Local APIC ID of the CPU.
/// \return No value.
void cpu_local_init(uint32_t lapic_id);

/// \brief True once CR4.SMAP is enabled; gates the stac/clac in the user-copy paths,
/// which are #UD instructions when SMAP is off.
extern bool cpu_smap_active;

/// \brief Enable NX, SMEP and SMAP where the CPU supports them. Must be called on
/// every CPU (EFER and CR4 are per-CPU), before any user process runs.
///
/// \return No value.
void cpu_enable_protections(void);
bool cpu_pat_enabled(void);

#endif
