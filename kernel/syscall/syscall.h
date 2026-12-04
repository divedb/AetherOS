#ifndef KERNEL_SYSCALL_SYSCALL_H
#define KERNEL_SYSCALL_SYSCALL_H

#include <stdint.h>

/// \brief Set up EFER.SCE, STAR, LSTAR, FMASK MSRs.
///
/// \return No value.
void syscall_init(void);

/// \brief Called from syscall_entry.asm with (nr, a0..a4) in rdi,rsi,rdx,r10,r8,r9.
/// Returns value placed in rax on sysretq.
///
/// \param nr Nr.
/// \param a0 A0.
/// \param a1 A1.
/// \param a2 A2.
/// \param a3 A3.
/// \param a4 A4.
/// \return value placed in rax on sysretq.
int64_t syscall_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4);

#endif
