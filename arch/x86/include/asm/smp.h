#ifndef KERNEL_ARCH_X86_64_SMP_H
#define KERNEL_ARCH_X86_64_SMP_H

#include "drivers/acpi/acpi.h"

/// \brief Start all APs found in the MADT. Returns the number of APs started.
///
/// \param madt Madt.
/// \return the number of APs started.
uint32_t smp_init(const struct acpi_madt_info *madt);

/// \brief AP C entry point — called from the trampoline after entering 64-bit mode.
///
/// \return No value.
void ap_entry(void);

/// \brief Number of CPUs actually running, including the BSP.  1 until smp_init runs.
///
/// \return Result of type uint32_t.
uint32_t smp_cpus_online(void);

#endif
