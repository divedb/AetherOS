#include <aether/acpi.h>
#include <aether/ahci.h>
#include <aether/ext2_fs.h>
#include <aether/fb.h>
#include <aether/fs.h>
#include <aether/gui/desktop.h>
#include <aether/gui/fb_draw.h>
#include <aether/ktest/suites.h>
#include <aether/mm.h>
#include <aether/net.h>
#include <aether/nvme.h>
#include <aether/page.h>
#include <aether/panic.h>
#include <aether/pmm.h>
#include <aether/ps2kbd.h>
#include <aether/sched.h>
#include <aether/sched/task.h>
#include <aether/serial.h>
#include <aether/slab.h>
#include <aether/usb/hid.h>
#include <aether/usb/storage.h>
#include <aether/vmalloc.h>
#include <asm/apic.h>
#include <asm/bootinfo.h>
#include <asm/cpu.h>
#include <asm/gdt.h>
#include <asm/idt.h>
#include <asm/io.h>
#include <asm/io_apic.h>
#include <asm/nmi_probe.h>
#include <asm/smp.h>
#include <asm/syscall.h>
#include <asm/tlbflush.h>
#include <asm/tss.h>
#include <asm/vmm.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern char __kernel_virt_start[];
extern char __kernel_virt_end[];
extern char __kernel_phys_start[];
extern char __kernel_phys_end[];
extern char kernel_stack_guard[];

static void vmap_reaper_thread(void* arg) {
  (void)arg;
  for (;;) {
    vmalloc_reap();
    sched_sleep_ms(10);
  }
}

void kernel_main(const struct os_boot_info* boot_info);
static void kernel_gui_thread(void* arg);

static void validate_boot_info(const struct os_boot_info* boot_info) {
  if (boot_info == NULL) {
    panic("missing boot info");
  }

  if (boot_info->magic != OS_BOOTINFO_MAGIC) {
    panic("invalid boot info magic");
  }

  if (boot_info->version != OS_BOOTINFO_VERSION ||
      boot_info->size < sizeof(*boot_info)) {
    panic("unsupported boot info version");
  }

  if (boot_info->memory_map == 0 || boot_info->memory_map_size == 0 ||
      boot_info->memory_descriptor_size <
          sizeof(struct os_uefi_memory_descriptor)) {
    panic("invalid UEFI memory map");
  }

  if (boot_info->direct_map_base != OS_DIRECT_MAP_BASE ||
      boot_info->direct_map_size < OS_EARLY_DIRECT_MAP_SIZE) {
    panic("invalid direct map");
  }
}

static void kernel_gui_thread(void* arg) {
  (void)arg;
  desktop_init();
  for (;;) {
    desktop_tick();
    thread_yield();
  }
}

static void print_boot_summary(const struct os_boot_info* boot_info) {
  serial_write("kernel: higher-half entry reached\n");
  serial_write("kernel: virt=[");
  serial_write_hex((uint64_t)(uintptr_t)__kernel_virt_start);
  serial_write(", ");
  serial_write_hex((uint64_t)(uintptr_t)__kernel_virt_end);
  serial_write(") phys=[");
  serial_write_hex((uint64_t)(uintptr_t)__kernel_phys_start);
  serial_write(", ");
  serial_write_hex((uint64_t)(uintptr_t)__kernel_phys_end);
  serial_write(")\n");

  serial_write("kernel: loader phys=[");
  serial_write_hex(boot_info->kernel_phys_start);
  serial_write(", ");
  serial_write_hex(boot_info->kernel_phys_end);
  serial_write(") rsdp=");
  serial_write_hex(boot_info->rsdp);
  serial_write("\n");

  if (boot_info->framebuffer.base != 0) {
    serial_write("kernel: framebuffer ");
    serial_write_dec(boot_info->framebuffer.width);
    serial_write("x");
    serial_write_dec(boot_info->framebuffer.height);
    serial_write(" stride=");
    serial_write_dec(boot_info->framebuffer.pixels_per_scanline);
    serial_write(" base=");
    serial_write_hex(boot_info->framebuffer.base);
    serial_write("\n");
  }
}

static void run_early_self_checks(void) {
  uint64_t translated = 0;
  if (!vmm_virt_to_phys((uint64_t)(uintptr_t)&kernel_main, &translated)) {
    panic("VMM cannot translate kernel_main");
  }

  uint64_t page = pmm_alloc_page();
  if (page == PMM_ALLOC_FAILED || !pmm_address_in_range(page)) {
    panic("PMM allocation failed");
  }
  pmm_free_page(page);

  serial_write("selftest: kernel_main phys=");
  serial_write_hex(translated);
  serial_write(" pmm_alloc=");
  serial_write_hex(page);
  serial_write("\n");
}

void kernel_main(const struct os_boot_info* boot_info) {
  serial_init();
  serial_write("\n");
  serial_write("kernel: serial online\n");

  validate_boot_info(boot_info);
  print_boot_summary(boot_info);

  x86_64_gdt_init();
  serial_write("kernel: gdt installed\n");

  /// \brief NX/SMEP/SMAP, before anything can touch user memory. APs do the
  /// same in ap_entry — EFER and CR4 are per-CPU.
  cpu_enable_protections();

  tss_init();
  serial_write("kernel: tss installed\n");

  syscall_init();

  x86_64_idt_init();
  /// \brief Shootdown IPI gate.  Harmless before the APs exist: with one CPU
  /// online tlb_shootdown_page is a no-op.
  tlb_init();
  /// \brief NMI watchdog probe gate, on IST2.  Also harmless until fired:
  /// nothing in the kernel receives NMI except this probe.
  nmi_probe_init();
  serial_write("kernel: idt installed\n");

  fb_init(&boot_info->framebuffer, boot_info->direct_map_base);
  fb_clear(0x00101820U);

  pmm_init(boot_info);
  vmm_init(boot_info);
  vmm_harden_direct_map();

  if (!vmm_unmap((uint64_t)(uintptr_t)kernel_stack_guard)) {
    panic("failed to install stack guard page");
  }
  serial_write("kernel: stack guard page installed\n");
  /// \brief Per-page metadata + refcounts, before the first post-boot
  /// allocation (heap_init) so nothing allocates its way past the memmap
  /// derive.
  page_init(boot_info);
  pmm_finish_init();
  heap_init();
  /// \brief The shared zero page behind Phase 4's lazy anonymous VMAs:
  /// read faults map it read-only, writes copy into a private page.  It is
  /// reserved, so no teardown path can hand it back to the PMM.
  mm_zero_page_init();
  fb_remap(&boot_info->framebuffer);

  acpi_init(boot_info->rsdp, boot_info->direct_map_base);
  const struct acpi_madt_info* madt = acpi_madt();

  if (madt == NULL) {
    panic("ACPI MADT not found");
  }

  lapic_init(madt->local_apic_base, boot_info->direct_map_base);
  pmm_enable_pcp();
  heap_enable_percpu();
  apic_timer_init();
  serial_write("kernel: lapic and timer online\n");

  if (madt->ioapic_found) {
    ioapic_init(madt->ioapic_base, madt->ioapic_id, madt->ioapic_gsi_base,
                boot_info->direct_map_base);
    serial_write("kernel: ioapic online\n");
  }

  sched_init();
  serial_write("kernel: scheduler online\n");

  run_early_self_checks();

  ahci_init();
  nvme_init();
  usb_init();
  ext2_init();
  vfs_init();
  ps2kbd_init();
  usb_hid_init();

  fb_draw_init();

  net_init();

  uint32_t aps = smp_init(madt);
  /// \brief From here on a kernel-half unmap or permission change must be
  /// broadcast: the page tables above the direct map are shared by every CPU.
  tlb_set_cpu_count(1U + aps);
  serial_write("kernel: smp init done\n");

  ktest_run_all();

  if (!thread_create(vmap_reaper_thread, NULL)) {
    panic("vmalloc: reaper startup failed");
  }

  /// \brief Try loading /bin/login from ext2; fall back to the embedded shell
  /// blob.
  {
    extern const uint8_t shell_elf_start[], shell_elf_end[];
    bool launched = false;
    vfs_file_t* lfd = NULL;
    if (vfs_open_file("/bin/login", VFS_O_RDONLY, NULL, &lfd) == 0) {
      /// \brief Demand-paged load (Phase 5): only the ELF header and
      /// program headers are read at spawn; text pages fault in
      /// through the page cache as the program runs.  The old
      /// whole-image read (and its 4 MiB cap) is gone.
      elf_load_result_t r;
      if (elf_load_node(lfd->node, &r)) {
        struct task_struct* lp = process_create_from_result(&r);
        if (lp) {
          process_start(lp);
          launched = true;
        }
      }
      vfs_file_put(lfd);
    }
    if (!launched) {
      serial_write("kernel: /bin/login not found, using embedded shell\n");
      process_create_from_elf(shell_elf_start,
                              (uint64_t)(shell_elf_end - shell_elf_start));
    }
  }

  /// \brief Start the GUI desktop thread.
  if (thread_create(kernel_gui_thread, NULL) == NULL) {
    serial_write("kernel: no memory for the GUI thread; desktop disabled\n");
  }

  /// \brief The roadmap's yardstick for the I/O path: what the boot actually
  /// cost the disk, before any user session adds to it.
  vfs_report_boot_io();

  serial_write("kernel: initialization complete\n");

  /// \brief Enable interrupts so the scheduler can run the user process,
  /// then idle.
  for (;;) {
    __asm__ volatile("sti; hlt" ::: "memory");
  }
}
