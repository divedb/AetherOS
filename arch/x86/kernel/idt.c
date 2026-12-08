#include <asm/idt.h>

#include <stddef.h>
#include <stdint.h>

#include <aether/panic.h>
#include "drivers/tty/serial/serial.h"
#include "mm/mm.h"
#include "mm/uaccess.h"
#include <asm/vmm.h>
#include <aether/sched/task.h>
#include <aether/sched.h>
#include <aether/sched/task.h>

#define IDT_INTERRUPT_GATE 0x8eU
#define KERNEL_CODE_SELECTOR 0x08U

struct idt_entry {
	uint16_t offset_low;
	uint16_t selector;
	uint8_t ist;
	uint8_t attributes;
	uint16_t offset_mid;
	uint32_t offset_high;
	uint32_t reserved;
} __attribute__((packed));

struct idtr {
	uint16_t limit;
	uint64_t base;
} __attribute__((packed));

extern void (*x86_64_isr_stub_table[])(void);

static struct idt_entry idt[256];

static void lidt(const struct idtr *idtr)
{
	__asm__ volatile("lidt (%0)" : : "r"(idtr) : "memory");
}

static void idt_set_gate(uint8_t vector, void (*handler)(void))
{
	uint64_t address = (uint64_t)(uintptr_t)handler;
	idt[vector].offset_low = (uint16_t)(address & 0xffffU);
	idt[vector].selector = KERNEL_CODE_SELECTOR;
	idt[vector].ist = 0;
	idt[vector].attributes = IDT_INTERRUPT_GATE;
	idt[vector].offset_mid = (uint16_t)((address >> 16U) & 0xffffU);
	idt[vector].offset_high = (uint32_t)((address >> 32U) & 0xffffffffU);
	idt[vector].reserved = 0;
}

void idt_install_gate(uint8_t vector, void (*handler)(void), uint8_t ist)
{
	idt_set_gate(vector, handler);
	idt[vector].ist = ist;
}

/// \brief The IDT itself is shared -- every CPU wants the same handlers -- but IDTR is a
/// per-CPU register, so each CPU must execute its own lidt.  An AP that skipped
/// this ran with the IDTR left by INIT (base 0, limit 0xffff), so the first
/// interrupt or exception on that core would have been fatal.
///
/// \return No value.
void x86_64_idt_load(void)
{
	struct idtr idtr = {
		.limit = sizeof(idt) - 1U,
		.base = (uint64_t)(uintptr_t)idt,
	};
	lidt(&idtr);
}

void x86_64_idt_init(void)
{
	for (uint8_t vector = 0; vector < 32U; ++vector) {
		idt_set_gate(vector, x86_64_isr_stub_table[vector]);
	}
	idt[14].ist = 3; ///< \brief #PF can report a stack guard hit without using that stack
	idt[8].ist = 1;  ///< \brief #DF uses IST1 so a corrupt RSP doesn't triple-fault

	x86_64_idt_load();
}

static uint64_t read_cr2(void)
{
	uint64_t cr2;
	__asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
	return cr2;
}

void x86_64_exception_dispatch(struct x86_64_interrupt_frame *frame)
{
	int user_mode = (frame->cs & 3U) == 3U;

	/// \brief Kernel-mode fault inside a user-copy routine (copy_to/from_user): recover
	/// via the exception table and return an error instead of panicking. Covers
	/// #PF (14, unmapped page) and #GP (13, non-canonical user pointer).
	if (!user_mode && (frame->vector == 14U || frame->vector == 13U)) {
		uint64_t fixup = extable_lookup(frame->rip);
		/// \brief A user page that is simply not faulted in yet (demand
		/// paging) is resolved first, as Linux's do_user_addr_fault does;
		/// only an access the VMAs refuse takes the fixup.  The user RSP
		/// for stack growth is the last qword of the syscall frame.
		if (fixup != 0 && frame->vector == 14U) {
			struct task_struct *t = task_current();
			struct task_struct *proc = task_current_process();
			uint64_t addr = read_cr2();
			if (t != NULL && proc != NULL && proc->mm != NULL &&
				addr < MM_USER_TOP &&
				mm_fault(proc->mm, addr, frame->error_code,
					((const uint64_t *)t->kstack_top)[-1])) {
				return;
			}
		}
		if (fixup != 0) {
			frame->rip = fixup;
			return;
		}
	}

	/* User-mode #PF: the VMA fault reconciler (Phase 4 demand paging).
	 * It materializes anonymous pages (zero page on read, private page on
	 * write, copy-on-write onto the zero page), grows the stack VMA
	 * downward within its cap, and resumes spurious faults.  False means
	 * policy violation or OOM: fall through to the segfault kill. */
	if (user_mode && frame->vector == 14U) {
		struct task_struct *proc = task_current_process();
		if (proc != NULL && proc->mm != NULL &&
			mm_fault(proc->mm, read_cr2(), frame->error_code,
				frame->rsp)) {
			return;
		}
	}

	serial_write("exception vector=");
	serial_write_hex(frame->vector);
	serial_write(" error=");
	serial_write_hex(frame->error_code);
	serial_write(" rip=");
	serial_write_hex(frame->rip);
	serial_write(" cs=");
	serial_write_hex(frame->cs);
	serial_write(" rsp=");
	serial_write_hex(user_mode ? frame->rsp : 0);
	if (frame->vector == 14U) {
		serial_write(" cr2=");
		serial_write_hex(read_cr2());
	}
	serial_write(user_mode ? " [user]\n" : " [kernel]\n");
	serial_write("  rax="); serial_write_hex(frame->rax);
	serial_write(" rbx="); serial_write_hex(frame->rbx);
	serial_write(" rcx="); serial_write_hex(frame->rcx);
	serial_write(" rdx="); serial_write_hex(frame->rdx);
	serial_write("\n  rsi="); serial_write_hex(frame->rsi);
	serial_write(" rdi="); serial_write_hex(frame->rdi);
	serial_write(" rbp="); serial_write_hex(frame->rbp);
	serial_write("\n  r8=");  serial_write_hex(frame->r8);
	serial_write(" r9=");  serial_write_hex(frame->r9);
	serial_write(" r10="); serial_write_hex(frame->r10);
	serial_write(" r11="); serial_write_hex(frame->r11);
	serial_write("\n  r12="); serial_write_hex(frame->r12);
	serial_write(" r13="); serial_write_hex(frame->r13);
	serial_write(" r14="); serial_write_hex(frame->r14);
	serial_write(" r15="); serial_write_hex(frame->r15);
	serial_write("\n");

	if (user_mode) {
		struct task_struct *proc = task_current_process();
		if (proc) {
			serial_write("segfault: killing pid=");
			serial_write_dec(proc->pid);
			serial_write("\n");
			process_kill(proc);
		}
		struct task_struct *t = task_current();
		if (t) {
			__asm__ volatile("cli" ::: "memory");
			t->state = THREAD_DEAD;
			SCHED_YIELD();
		}
		for (;;) __asm__ volatile("hlt");
	}

	panic("unhandled CPU exception");
}

