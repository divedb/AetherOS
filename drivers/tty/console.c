#include "drivers/tty/console.h"

#include <stddef.h>
#include <stdint.h>

#include "drivers/input/input.h"
#include "drivers/tty/serial/serial.h"
#include "fs/vfs.h"
#include <aether/sched/task.h>
#include <aether/sched.h>
#include <aether/spinlock.h>

/// \brief The console as an open file description.  Reading it is the tty input path
/// (keyboard + serial, line buffered, Ctrl+D for EOF); writing it is the
/// serial output.  One immortal singleton backs stdin/stdout/stderr in every
/// fresh process until something redirects them.

/// \brief Draining COM1 has to be atomic across CPUs.  Two call sites pull from it --
/// the console read path and sys_waitpid's Ctrl+C watcher -- and each did
/// read-a-char-then-push-a-char with nothing held.  On one CPU that is
/// harmless; once a second CPU actually began running threads, the two
/// interleaved between the read and the push and delivered characters to the
/// input ring out of order, so a typed "/bin/rm ..." reached the shell as
/// "/in/rm ..." with the 'b' arriving after the newline, on the *next* line.
/// input_push has its own lock, but that only protects the ring, not the
/// read/push pair.  Order: console_lock -> the input ring's lock.
static spinlock_t console_lock = SPINLOCK_INIT;

/// \brief Move anything waiting in the UART into the shared input ring.
/// Console input merges serial (COM1) and any keyboard (PS/2 or USB HID), so
/// the shell works whether the machine has a serial port, only a USB
/// keyboard, or both.  Draining serial *into the ring* rather than reading
/// the two sources side by side leaves exactly one ordered queue with one
/// consumer: a watcher that only wants to spot Ctrl+C can then peek it
/// without dequeuing a keystroke that belongs to whoever is really reading
/// the console.
///
/// \return No value.
void console_fill(void)
{
    uint64_t f = spinlock_acquire_irqsave(&console_lock);
    for (char c = serial_read_char(); c; c = serial_read_char())
        input_push(c);
    spinlock_release_irqrestore(&console_lock, f);
}

static int64_t console_file_read(vfs_file_t *f, void *buf, uint32_t count)
{
    (void)f;
    uint8_t *p = (uint8_t *)buf;
    uint32_t n = 0;
    /// \brief Announce that this process owns the console, so an ancestor polling for
    /// Ctrl+C does not mistake it for a job to kill (see struct task_struct).
    struct task_struct *self = task_current_process();
    if (self) self->in_console_read = true;
    while (n < count) {
        __asm__ volatile("sti" ::: "memory");   ///< \brief allow timer IRQ so int $SCHED_YIELD_VECTOR yields
        console_fill();
        char c = input_getchar();
        if (!c) {
            SCHED_YIELD();  ///< \brief yield, stay READY
            continue;
        }
        if (c == '\r') c = '\n';
        if (c == 4) {            ///< \brief Ctrl+D = EOF
            if (n > 0) break;
            if (self) self->in_console_read = false;
            return 0;
        }
        p[n++] = (uint8_t)c;
        if (c == '\n') break;
    }
    if (self) self->in_console_read = false;
    return (int64_t)n;
}

static int64_t console_file_write(vfs_file_t *f, const void *buf, uint32_t count)
{
    (void)f;
    const uint8_t *p = (const uint8_t *)buf;
    for (uint32_t i = 0; i < count; ++i) serial_write_char(p[i]);
    return (int64_t)count;
}

static const vfs_file_ops_t console_file_ops = {
    .read  = console_file_read,
    .write = console_file_write,
    /// \brief Streams cannot seek; the generic layer reports -EINVAL.
};

/// \brief Immortal: VFS_F_IMMORTAL makes every get/put a no-op, so installing the
/// same object as stdio in any number of processes is safe and closing it
/// never tears anything down.
static vfs_file_t s_console_file = {
    .fops   = &console_file_ops,
    .node   = NULL,
    .priv   = NULL,
    .offset = 0,
    .flags  = 0,
    .fflags = VFS_F_IMMORTAL,
    .ref    = 1,
};

vfs_file_t *console_file(void)
{
    return &s_console_file;
}
