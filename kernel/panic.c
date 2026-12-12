#include <aether/panic.h>
#include <aether/serial.h>
#include <asm/io.h>

void panic(const char* message) {
  cpu_cli();
  serial_write("kernel panic: ");
  serial_write(message);
  serial_write("\n");

  for (;;) {
    cpu_halt();
  }
}
