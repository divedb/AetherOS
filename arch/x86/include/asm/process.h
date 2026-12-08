#ifndef KERNEL_ARCH_X86_64_PROCESS_H
#define KERNEL_ARCH_X86_64_PROCESS_H

#include <stdint.h>

/// \file arch/x86/include/asm/process.h
///
/// \brief The architecture half of task creation: the register state a
/// new task's kernel stack starts with, and the initial-frame builders
/// that produce it.  Mirrors what Linux keeps in
/// arch/x86/kernel/process.c (copy_thread / fork_frame).

/// \brief Complete ring-3 register state for a task that starts (or
/// restarts) in userland mid-program: a fork child's copy of its parent's
/// context, or a fresh image's clean slate.  The GP set is every register
/// user code can observe after a syscall — rax is where the fork return
/// value (0) goes.
struct user_ctx {
	uint64_t rax, rbx, rcx, rdx, rbp, rsi, rdi;
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
	uint64_t rip, rflags, rsp;
};

/// \brief Build a kernel-mode initial frame at `stack_top`: the 20-qword
/// layout the scheduler asm pops before iretq (15 GP + the hardware
/// frame), entered at thread_run_trampoline with fn/arg in rsi/rdi.
///
/// \param stack_top Top of the new kernel stack.
/// \param fn Entry function the trampoline calls.
/// \param arg Argument passed to fn.
/// \return The rsp the task should be resumed on (frame base).
uint64_t arch_init_kernel_frame(void *stack_top, void (*fn)(void *),
	void *arg);

/// \brief Build a user-mode initial frame at `stack_top` with user
/// selectors and every GP register the resumed context carries.
///
/// \param stack_top Top of the new kernel stack.
/// \param ctx Full user register state (rip/rflags/rsp plus all GP regs).
/// \return The rsp the task should be resumed on (frame base).
uint64_t arch_init_user_frame(void *stack_top, const struct user_ctx *ctx);

/// \brief Assembly trampoline (entry_64_switch.asm) that calls fn(arg) then
/// thread_exit.
///
/// \return No value.
void thread_run_trampoline(void);

#endif
