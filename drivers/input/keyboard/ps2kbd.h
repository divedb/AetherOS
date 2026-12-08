#ifndef KERNEL_DRIVERS_PS2KBD_H
#define KERNEL_DRIVERS_PS2KBD_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Initialise PS/2 keyboard (IRQ1, vector 0x21).
///
/// \return No value.
void ps2kbd_init(void);

/// \brief Keystrokes are pushed into the shared console ring (drivers/input/input.h); there is no
/// driver-private buffer to poll.

#endif
