#include "arch/x86_64/process.h"

#include <stdint.h>

/// \file kernel/arch/x86_64/process.c
///
/// \brief copy_thread's AetherOS analog: the initial stack frame a new
/// task is dispatched into.  Kernel tasks enter thread_run_trampoline
/// through a kernel iretq frame; user tasks enter at ctx->rip through a
/// user iretq frame carrying the full GP register set — the fork child's
/// rax=0 return or a fresh image's clean slate.

/// \brief Initial kernel stack frame layout (20 qwords, growing downward from
/// stack_top). Pushed order matches apic_timer_isr in sched_asm.asm:
/// rax, rbx, rcx, rdx, rbp, rdi, rsi, r8..r15  (15 GP regs)
/// + hardware iretq frame: RIP, CS, RFLAGS, RSP, SS
/// After apic_timer_isr pops r15..rax and executes iretq, the CPU restores
/// RIP/CS/RFLAGS and RSP/SS from the hardware frame.
#define FRAME_QWORDS 20   ///< \brief 15 GP + 5 hardware

/// \brief Indices within the 20-qword frame (from lowest address = index 0).
#define IDX_R15  0
#define IDX_R14  1
#define IDX_R13  2
#define IDX_R12  3
#define IDX_R11  4
#define IDX_R10  5
#define IDX_R9   6
#define IDX_R8   7
#define IDX_RSI  8   ///< \brief fn
#define IDX_RDI  9   ///< \brief arg
#define IDX_RBP  10
#define IDX_RDX  11
#define IDX_RCX  12
#define IDX_RBX  13
#define IDX_RAX  14
#define IDX_RIP  15
#define IDX_CS   16
#define IDX_RFLAGS 17
#define IDX_RSP  18   ///< \brief restored RSP after iretq
#define IDX_SS   19

uint64_t arch_init_kernel_frame(void *stack_top, void (*fn)(void *),
	void *arg)
{
	uint64_t *frame = (uint64_t *)stack_top - FRAME_QWORDS;
	for (int i = 0; i < FRAME_QWORDS; ++i) {
		frame[i] = 0;
	}
	frame[IDX_RSI]    = (uint64_t)(uintptr_t)fn;
	frame[IDX_RDI]    = (uint64_t)(uintptr_t)arg;
	frame[IDX_RIP]    = (uint64_t)(uintptr_t)thread_run_trampoline;
	frame[IDX_CS]     = 0x08ULL;              ///< \brief kernel code selector
	frame[IDX_RFLAGS] = 0x202ULL;             ///< \brief IF=1, reserved bit 1
	frame[IDX_RSP]    = (uint64_t)(uintptr_t)stack_top;
	frame[IDX_SS]     = 0x10ULL;              ///< \brief kernel data selector
	return (uint64_t)(uintptr_t)frame;
}

uint64_t arch_init_user_frame(void *stack_top, const struct user_ctx *ctx)
{
	uint64_t *frame = (uint64_t *)stack_top - FRAME_QWORDS;
	for (int i = 0; i < FRAME_QWORDS; ++i) {
		frame[i] = 0;
	}
	frame[IDX_R15] = ctx->r15;
	frame[IDX_R14] = ctx->r14;
	frame[IDX_R13] = ctx->r13;
	frame[IDX_R12] = ctx->r12;
	frame[IDX_R11] = ctx->r11;
	frame[IDX_R10] = ctx->r10;
	frame[IDX_R9]  = ctx->r9;
	frame[IDX_R8]  = ctx->r8;
	frame[IDX_RSI] = ctx->rsi;
	frame[IDX_RDI] = ctx->rdi;
	frame[IDX_RBP] = ctx->rbp;
	frame[IDX_RDX] = ctx->rdx;
	frame[IDX_RCX] = ctx->rcx;
	frame[IDX_RBX] = ctx->rbx;
	frame[IDX_RAX] = ctx->rax;
	frame[IDX_RIP]    = ctx->rip;
	frame[IDX_CS]     = 0x33ULL;   ///< \brief GDT_USER_CODE_64, RPL=3
	frame[IDX_RFLAGS] = ctx->rflags;
	frame[IDX_RSP]    = ctx->rsp;
	frame[IDX_SS]     = 0x2bULL;   ///< \brief GDT_USER_DATA, RPL=3
	return (uint64_t)(uintptr_t)frame;
}
