#include "drivers/input/keyboard/ps2kbd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/idt.h"
#include "arch/x86_64/ioapic.h"
#include "arch/x86_64/apic.h"
#include "drivers/input/input.h"
#include "drivers/tty/serial/serial.h"
#include "sched/sched.h"
#include "task/task.h"

#define KBD_DATA_PORT  0x60U
#define KBD_STATUS_PORT 0x64U
#define KBD_VECTOR      0x21U  ///< \brief IRQ1 = GSI1 → vector 0x21

/// \brief Minimal US QWERTY scancode → ASCII map (set 1, make codes).
static const char s_scan_ascii[128] = {
    0,   0,  '1','2','3','4','5','6','7','8','9','0','-','=', 8,  '\t', ///< \brief 0x00-0x0F
  'q','w','e','r','t','y','u','i','o','p','[',']','\n',  0, 'a', 's',  ///< \brief 0x10-0x1F
  'd','f','g','h','j','k','l',';','\'','`',  0, '\\','z','x','c','v', ///< \brief 0x20-0x2F
  'b','n','m',',','.','/',  0, '*',  0, ' ',  0,  0,  0,  0,  0,  0,  ///< \brief 0x30-0x3F
    0,  0,  0,  0,  0,  0,  0, '7','8','9','-','4','5','6','+','1',   ///< \brief 0x40-0x4F
  '2','3','0','.',  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,   ///< \brief 0x50-0x5F
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,   ///< \brief 0x60-0x6F
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,   ///< \brief 0x70-0x7F
};

static const char s_scan_ascii_shift[128] = {
    0,   0, '!','@','#','$','%','^','&','*','(',')','_','+', 8, '\t',
  'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',  0, 'A', 'S',
  'D','F','G','H','J','K','L',':','"', '~',  0, '|', 'Z','X','C','V',
  'B','N','M','<','>','?',  0, '*',  0, ' ',  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0, '7','8','9','-','4','5','6','+','1',
  '2','3','0','.',  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
};

/// \brief Decoded characters go straight into the shared console ring (drivers/input/input.c);
/// this driver keeps no buffer of its own.
static volatile bool    s_shift;
static volatile bool    s_caps;

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

/// \brief Declared in IDT.
///
/// \return No value.
extern void ps2kbd_isr(void);

/// \brief C handler called from assembly stub.
///
/// \return No value.
void ps2kbd_handler(void)
{
    uint8_t scan = inb(KBD_DATA_PORT);
    bool release = (scan & 0x80U) != 0;
    uint8_t code = scan & 0x7fU;

    if (code == 0x2a || code == 0x36) { ///< \brief left/right shift
        s_shift = !release;
        goto eoi;
    }
    if (code == 0x3a && !release) { ///< \brief caps lock
        s_caps = !s_caps;
        goto eoi;
    }
    if (release) goto eoi;

    char c = s_shift ? s_scan_ascii_shift[code] : s_scan_ascii[code];
    if (c >= 'a' && c <= 'z' && s_caps) c = (char)(c - 32);
    if (c == 0) goto eoi;

    /// \brief Feed the shared console input ring that sys_read(fd=0) drains.
    input_push(c);
eoi:
    lapic_eoi();
}

void ps2kbd_init(void)
{
    /// \brief Flush any pending bytes.
    while (inb(KBD_STATUS_PORT) & 1) inb(KBD_DATA_PORT);

    /// \brief Register ISR — ps2kbd_isr is defined in an ASM stub below.
    /// We register as a simple C handler via a small trampoline.
    idt_install_gate(KBD_VECTOR, ps2kbd_isr, 0);

    /// \brief Route IRQ1 (GSI1) to this CPU at vector 0x21.
    ioapic_route(1, KBD_VECTOR, 0, false, false);
    ioapic_unmask(1);

    serial_write("ps2kbd: IRQ1 enabled\n");
}

