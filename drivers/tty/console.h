#ifndef KERNEL_CORE_CONSOLE_H
#define KERNEL_CORE_CONSOLE_H

#include "fs/vfs.h"

/// \brief The shared console input path.

/// \brief Drain pending serial input into the shared keyboard ring (order-preserving,
/// SMP-atomic).  Called by the console read path and by sys_waitpid's Ctrl+C
/// watcher.
///
/// \return No value.
void console_fill(void);

/// \brief The console as an open file description: stdin/stdout/stderr for every
/// fresh process until redirected.  The object is immortal and shared —
/// console_file() never needs releasing.
///
/// \return Result of type vfs_file_t *.
vfs_file_t *console_file(void);

#endif
