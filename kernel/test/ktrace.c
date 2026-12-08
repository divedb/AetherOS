#include "test/ktrace.h"

#include <stddef.h>

#include "arch/x86_64/apic.h"
#include "drivers/tty/serial/serial.h"

#define KTRACE_SLOTS 32768u

typedef struct {
    uint64_t seq;
    uint32_t cpu;
    uint32_t ev;
    uint32_t a;
    uint32_t b;
} ktrace_rec_t;

static ktrace_rec_t ring[KTRACE_SLOTS];
static uint64_t     ring_next;
static int          sched_events_on;

void ktrace_set_sched(int on)
{
    sched_events_on = on;
}

void ktrace(enum ktrace_ev ev, uint32_t a, uint32_t b)
{
    switch (ev) {
    case KTRACE_DISPATCH:
    case KTRACE_REQUEUE:
    case KTRACE_REAPSET:
    case KTRACE_SLEEPWAKE:
    case KTRACE_OFFCPU:
    case KTRACE_SLEEP:
    case KTRACE_RQTAKE:
    case KTRACE_RQADD:
        if (!sched_events_on) return;
        break;
    default:
        break;
    }
    uint64_t slot = __atomic_fetch_add(&ring_next, 1, __ATOMIC_RELAXED);
    ktrace_rec_t *r = &ring[slot % KTRACE_SLOTS];
    r->cpu = (uint32_t)(lapic_id() & 0xffu);
    r->ev  = (uint32_t)ev;
    r->a   = a;
    r->b   = b;
    /// \brief seq last: a record is only readable once its seq matches its slot.
    __atomic_store_n(&r->seq, slot, __ATOMIC_RELEASE);
}

void ktrace_dump_tail(uint32_t n)
{
    uint64_t total =
        __atomic_load_n(&ring_next, __ATOMIC_RELAXED);
    uint64_t start = total > n ? total - n : 0;

    static const char *names[] = {
        [KTRACE_DISPATCH]  = "DISPATCH",
        [KTRACE_REQUEUE]   = "REQUEUE",
        [KTRACE_REAPSET]   = "REAPSET",
        [KTRACE_SLEEPWAKE] = "SLEEPWAKE",
        [KTRACE_OFFCPU]    = "OFFCPU",
        [KTRACE_WAKE]      = "WAKE",
        [KTRACE_KILL]      = "KILL",
        [KTRACE_MENQ]      = "MENQ",
        [KTRACE_MTAKEN]    = "MTAKEN",
        [KTRACE_MREL]      = "MREL",
        [KTRACE_MPOP]      = "MPOP",
        [KTRACE_TEXIT]     = "TEXIT",
        [KTRACE_SLEEP]     = "SLEEP",
        [KTRACE_RQTAKE]    = "RQTAKE",
        [KTRACE_RQADD]     = "RQADD",
    };

    for (uint64_t s = start; s < total; s++) {
        const ktrace_rec_t *r = &ring[s % KTRACE_SLOTS];
        if (__atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) != s) continue;
        const char *nm = (r->ev <= KTRACE_RQADD) ? names[r->ev] : "?";
        if (!nm) nm = "?";
        serial_write("kt:");
        serial_write_dec(s);
        serial_write(" cpu");
        serial_write_dec(r->cpu);
        serial_write(" ");
        serial_write(nm);
        serial_write(" t");
        serial_write_dec(r->a);
        if (r->b != 0 || r->ev == KTRACE_WAKE) {
            serial_write(" b");
            serial_write_dec(r->b);
        }
        serial_write("\n");
    }
}
