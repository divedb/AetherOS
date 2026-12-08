# Design: a Linux-shaped source tree for AetherOS

Status: proposal. This is a design document only. No files have been moved,
and no source, build rule, linker script, or script has been changed.

Reference: Linux **v6.12** (tag `v6.12` in torvalds/linux). Every upstream
path below is relative to that tag
(`https://github.com/torvalds/linux/tree/v6.12/<path>`). Each path was checked
against the tag while this document was written.

Scope: where every directory, source file, and header in the repository
should live; the include conventions that follow from that; and a staged
migration in which every stage builds and boots. Splitting mixed-purpose files
is a separate later track (§4.3). The remaining `task_struct` work is also
separate (§5.11).

---

## 0. Summary

- **Flatten `kernel/` into Linux's top-level subsystems.** `kernel/mm` becomes
  `mm/`, `kernel/fs` becomes `fs/`, and the same goes for `block/`, `drivers/`,
  `net/`, `lib/`, and `init/`. `kernel/arch/x86_64` becomes `arch/x86/`. The
  `kernel/` directory stays, but with Linux's meaning: core code (fork, exit,
  pid, cred, panic, `locking/`, `sched/`, `dma/`, `trace/`). `kernel/core/`,
  `kernel/task/`, `kernel/syscall/`, and `kernel/test/` go away.
- **The UEFI loader becomes `arch/x86/boot/efi/`.** It is an x86-64 boot
  program that produces `BOOTX64.EFI`, so it belongs under `arch/x86/boot/`.
  That is where Linux keeps the code that runs before the x86 kernel.
- **Three header namespaces**, plus subsystem-private headers next to their
  code:
  - `include/aether/`: architecture-independent, shared across subsystems.
  - `include/uapi/aether/`: the kernel–user-space ABI.
  - `arch/x86/include/asm/`: x86-specific internal headers.
  - `arch/x86/include/uapi/asm/`: x86-specific ABI, such as syscall numbers.

  `include/os/` and `include/util/` are retired header by header (§3.4).
- **The AetherOS identity is kept** in these places:
  - `gui/`: a top-level kernel GUI subsystem with no Linux counterpart.
  - `user/`: the base system (tinylibc, shell, `/bin`).
  - `usr/`: the kernel objects that embed user ELF images, as Linux's
    `usr/initramfs_data.S` embeds the initramfs.
  - ktest instead of KUnit, NASM `.asm` instead of GAS `.S`, one explicit
    Makefile, and `docs/`.
- **The migration has nine stages (M0–M8).** The stages that only move files
  are checked by comparing **stripped `kernel.elf` and `bootloader.so` byte for
  byte** against a baseline, on top of the existing boot and userland tests.
  This works because the tree never uses `__FILE__` and builds without `-g`.
  A stage that sneaks in a behaviour change fails the comparison. That keeps
  the migration mechanically separate from the `task_struct` work.

---

## 1. Inventory of the current tree

At commit `940935c` (after `task_struct` Stage 3):

| Concern | Where it lives today | Notes |
|---|---|---|
| Architecture (x86-64) | `kernel/arch/x86_64/` — `apic.c ioapic.c cpu.c gdt.c gdt_load.asm idt.c interrupts.asm tss.c smp.c smp_trampoline*.asm tlb.c tlb_isr.asm nmi_probe.c process.c sched_asm.asm syscall_entry.asm entry.asm`, headers beside them, `io.h` header-only | Kernel entry and boot stack (`entry.asm`), IDT and exception dispatch including `#PF`, the context-switch and timer-entry asm, the SYSCALL entry stub, the AP trampoline, TLB shootdown, LAPIC and IOAPIC |
| Arch code outside `arch/` | `kernel/mm/vmm.c` (4-level page tables, CR3, `invlpg`, PTE bits in `vmm.h`), `kernel/mm/uaccess.c` (exception-table lookup, STAC/CLAC copies), `kernel/drivers/pci/pci.c` (port `0xCF8` config access), `kernel/core/spinlock.c` (`xchg`, `pause`, `pushfq; cli`), `kernel/syscall/syscall.c` (`IA32_STAR`/`LSTAR`/`FMASK` MSR setup), `kernel/drivers/input/ps2kbd_isr.asm`, `SCHED_YIELD()` (`int $0x22`) in `kernel/sched/sched.h`, `mm_switch()` (CR3) and `MM_USER_TOP` in `kernel/mm/mm.h` | These should move to `arch/` or be split (§4.3) |
| UEFI boot | `boot/x86_64/uefi/` — `main.c platform.c elf.c paging.c efi.h loader.h linker.ld` | A separate PE binary (`build/BOOTX64.EFI`). Built with `BOOT_CFLAGS`, which the pattern rule selects with `$(filter boot/%,$<)` |
| Boot–kernel interface | `include/os/bootinfo.h` | Used by the loader and by `init/main.c`, `mm/{page,pmm,vmm}`, `drivers/video/fb.h`, and `gui/fb_draw.c` |
| Kernel initialization | `kernel/init/main.c` | Holds `start_kernel`, x86 `setup_arch` work (GDT, TSS, IDT, LAPIC, IOAPIC, SMP), driver probing, launching `/bin/login` (the Linux `kernel_init` step), and two kernel threads |
| Kernel link | `kernel/linker.ld` | Repeats `KERNEL_VMA` and `KERNEL_LMA` from `bootinfo.h`; defines `__extable_start/end` and `__kernel_{virt,phys}_{start,end}` |
| Tasks | `kernel/task/{fork,exit,pid}.c`, `kernel/task/task.h` (`struct task_struct`, `CLONE_*`, lifecycle API) | Linux-shaped since `task_struct` Stages 0–3 (`13969cd`…`940935c`) |
| Scheduling | `kernel/sched/core.c`, `kernel/sched/sched.h` (used by 12 directories) | `thread_yield` is in `task/fork.c` |
| Credentials, locks, panic | `kernel/core/{cred,mutex,spinlock,panic}.{c,h}` | |
| Syscalls | `kernel/syscall/syscall.c` (1453 lines), `syscall.h` | MSR setup, dispatch, and almost every syscall body. `SYS_*` numbers, `PROT_*/MAP_*`, `WNOHANG`, and the `stat` layout are private `#define`s here |
| Memory management | `kernel/mm/` — `pmm.c buddy.c page.c heap.c vmalloc.c mm.c dma.c vmm.c uaccess.c`, `pmm_internal.h` | `mm.c` holds VMAs, mmap/brk/mprotect, faults, msync, and `mm_fork` |
| Page cache | `kernel/fs/pagecache/pagecache.c` | Holds the file cache, `block_read_full_page`, directory-block helpers, and mapping invalidation |
| Filesystems | `kernel/fs/` — `vfs.c` (1452 lines) `exec.c` (ELF loader) `file.c fs_struct.c pipe.c`, `ext2/ext2.c` (2231 lines) | `vfs.c` also contains the AHCI, NVMe, and USB-MSC block adapters and the root-mount probe |
| Block I/O | `kernel/block/blkdev.h`, `kernel/block/gpt.c` | |
| Drivers | `kernel/drivers/{acpi,ata,block,input,net,nvme,pci,tty,usb{,/hid,/storage},video}/` | Already grouped by class |
| Networking | `kernel/net/core/{eth,net,nic,socket}.c`, `kernel/net/ipv4/{arp,dhcp,dns,icmp,ipv4,tcp,udp}.c` | `nic.c` probes e1000 directly |
| Libraries | `kernel/lib/{string,checksum}.c`, `include/util/{math_util,mem_util}.h` | |
| Kernel GUI | `kernel/gui/{desktop,window,fb_draw,font8x16}.c` | Started as a kernel thread from `init/main.c`. Reads PS/2 input and the IPv4 address |
| In-kernel tests | `kernel/test/` — ktest framework (`ktest.c`), runner (`tests.c`), 19 `test_*.c` suites, and `ktrace.c` | `ktrace` is production tracing used by `core/mutex.c`, `sched/core.c`, and `task/exit.c`. It is not test code |
| Embedded user images | `user/hello/hello_blob.asm`, `user/shell/shell_blob.asm` (`incbin "build/*.elf"`) | Linked into `kernel.elf`. The shell is the fallback `init`; `hello` is used by `test_proc.c` |
| User space | `user/libc/` (tinylibc; its own copies of every ABI constant), `user/bin/*.c` (34 programs), `user/shell/`, `user/hello/` | Libc syscall wrappers use literal numbers |
| Host tools | `tools/mkpasswd.c` (seeds `/etc/shadow` during image build), `tools/stdio-selftest.c` (host test of tinylibc `snprintf`) | Both run as build steps |
| Image, run, and test tooling | `scripts/` — `make-disk.sh make-usb.sh mkiso.sh run-qemu.sh gdb-qemu.sh test-boot-qemu.sh test-userland-qemu.sh check-deps.sh` | They refer only to `build/` artifacts, not to source paths |
| CI | `.github/workflows/{ci,release}.yml` | Call `make` targets and `./scripts/check-deps.sh`. Release copies `build/kernel/kernel.elf`, `build/BOOTX64.EFI`, and `build/usb.img` |

Facts from the include graph that drive the header decisions (a full table is
in §3.6):

- The kernel builds with `-Iinclude -Ikernel` and includes headers as
  `"subsys/file.h"`. There are 612 such include lines. Every header is reachable
  from everywhere, so nothing marks a header as private.
- Headers with the most users: `drivers/tty/serial.h` (44 include lines),
  `lib/string.h` (40), `mm/vmm.h` (36), `mm/pmm.h` (34), `core/spinlock.h` (28),
  `task/task.h` (20, from 12 directories), `sched/sched.h` (18).
- `fs/vfs.c` includes `ahci.h`, `nvme.h`, `usb_msc.h`, and `gpt.h`.
  `net/core/nic.c` includes `e1000.h`. `gui/desktop.c` includes `ps2kbd.h` and
  `net/ipv4/ipv4.h`. In each case the dependency points the wrong way. Linux
  avoids it with registration: block devices, `pci_register_driver`, and the
  input layer.

---

## 2. Comparison with Linux v6.12 and the target tree

### 2.1 Concern-by-concern comparison

| Concern | Linux v6.12 | AetherOS today | Proposed |
|---|---|---|---|
| Kernel entry and boot stack | `arch/x86/kernel/head_64.S` | `kernel/arch/x86_64/entry.asm` | `arch/x86/kernel/head_64.asm` |
| Exception and IRQ stubs, SYSCALL entry, `__switch_to_asm` | `arch/x86/entry/entry_64.S` | `interrupts.asm`, `syscall_entry.asm`, `sched_asm.asm` | `arch/x86/entry/entry_64{,_syscall,_switch}.asm` |
| Syscall table | `arch/x86/entry/syscall_64.c`, `arch/x86/entry/syscalls/syscall_64.tbl` | `switch` in `syscall_dispatch` | Dispatch stays in `kernel/sys.c` for now; a table later (§4.3) |
| Syscall MSR setup | `arch/x86/kernel/cpu/common.c` (`syscall_init`) | `syscall.c` | Later split into `arch/x86/kernel/cpu/common.c` |
| CPU features and per-CPU data | `arch/x86/kernel/cpu/common.c`, `setup_percpu.c` | `cpu.c` | `arch/x86/kernel/cpu/common.c` |
| IDT | `arch/x86/kernel/idt.c`, `traps.c`; `arch/x86/mm/fault.c` | `idt.c` (all three) | `arch/x86/kernel/idt.c`; later split |
| LAPIC and IOAPIC | `arch/x86/kernel/apic/apic.c`, `apic/io_apic.c` | `apic.c`, `ioapic.c` | Same Linux paths |
| SMP bring-up | `arch/x86/kernel/smpboot.c`, `arch/x86/realmode/rm/trampoline_64.S`, `arch/x86/realmode/rmpiggy.S` | `smp.c`, `smp_trampoline.asm`, `smp_trampoline_blob.asm` | `arch/x86/kernel/smpboot.c`, `arch/x86/realmode/rm/trampoline_64.asm`, `arch/x86/realmode/rmpiggy.asm` |
| Arch thread setup (`copy_thread`) | `arch/x86/kernel/process.c` | `kernel/arch/x86_64/process.c` | `arch/x86/kernel/process.c` |
| NMI | `arch/x86/kernel/nmi.c`, `nmi_selftest.c` | `nmi_probe.c` (diagnostic) | `arch/x86/kernel/nmi_probe.c` |
| TLB shootdown | `arch/x86/mm/tlb.c` | `tlb.c`, `tlb_isr.asm` | `arch/x86/mm/` |
| Page tables | `arch/x86/mm/init_64.c`, `pgtable.c` | `kernel/mm/vmm.c` | `arch/x86/mm/vmm.c`; later split |
| User copy and exception table | `arch/x86/lib/usercopy_64.c`, `arch/x86/mm/extable.c`, `lib/strncpy_from_user.c` | `kernel/mm/uaccess.c` | `arch/x86/lib/usercopy_64.c`; later split |
| Kernel linker script | `arch/x86/kernel/vmlinux.lds.S` | `kernel/linker.ld` | `arch/x86/kernel/vmlinux.lds` |
| PCI config access | `arch/x86/pci/direct.c` | inside `drivers/pci/pci.c` | Later split |
| UEFI boot code | `drivers/firmware/efi/libstub/` (stub inside the kernel image; `x86-stub.c`), `arch/x86/boot/` (x86 boot image) | `boot/x86_64/uefi/` (separate loader binary) | `arch/x86/boot/efi/` (§2.3) |
| Boot image tooling | `arch/x86/boot/genimage.sh` (`make isoimage`) | `scripts/mkiso.sh` | `arch/x86/boot/mkiso.sh` |
| Kernel init | `init/main.c` (`start_kernel`, `kernel_init`), `init/do_mounts.c`, `arch/x86/kernel/setup.c` (`setup_arch`) | `kernel/init/main.c` | `init/main.c`; later split |
| Task creation | `kernel/fork.c`, `kernel/kthread.c` | `kernel/task/fork.c` | `kernel/fork.c` |
| Exit, wait, reap | `kernel/exit.c` | `kernel/task/exit.c` | `kernel/exit.c` |
| PIDs | `kernel/pid.c` | `kernel/task/pid.c` | `kernel/pid.c` |
| Scheduler | `kernel/sched/core.c`, `kernel/sched/sched.h` (private), `include/linux/sched.h` (public) | `kernel/sched/core.c`, `sched.h` (public) | `kernel/sched/core.c`; header to `include/aether/sched.h` |
| Credentials | `kernel/cred.c` | `kernel/core/cred.c` | `kernel/cred.c` |
| Panic | `kernel/panic.c` | `kernel/core/panic.c` | `kernel/panic.c` |
| Mutex and spinlock | `kernel/locking/mutex.c`, `kernel/locking/spinlock.c` | `kernel/core/` | `kernel/locking/` |
| Tracing | `kernel/trace/` | `kernel/test/ktrace.c` | `kernel/trace/ktrace.c` |
| DMA allocation | `kernel/dma/direct.c` | `kernel/mm/dma.c` | `kernel/dma/direct.c` |
| Buddy allocator | `mm/page_alloc.c` | `kernel/mm/buddy.c` | `mm/page_alloc.c` |
| Boot memory ranges | `mm/memblock.c` | `kernel/mm/pmm.c` (with the bitmap) | `mm/pmm.c` |
| Slab, `kmalloc` | `mm/slub.c`, `mm/slab_common.c` | `kernel/mm/heap.c` | `mm/heap.c` (header `slab.h`) |
| vmalloc | `mm/vmalloc.c` | `kernel/mm/vmalloc.c` | `mm/vmalloc.c` |
| VMAs, mmap, faults | `mm/mmap.c`, `mm/vma.c`, `mm/memory.c`, `mm/mprotect.c`, `mm/msync.c`; `dup_mmap` in `kernel/fork.c` | `kernel/mm/mm.c` | `mm/mm.c`; later split |
| `mm`-private header | `mm/internal.h` | `kernel/mm/pmm_internal.h` | `mm/internal.h` |
| Page cache | `mm/filemap.c`, `mm/truncate.c`, `fs/buffer.c` | `kernel/fs/pagecache/pagecache.c` | `mm/filemap.c`; later split |
| ELF loading | `fs/binfmt_elf.c` | `kernel/fs/exec.c` | `fs/binfmt_elf.c` |
| `execve` | `fs/exec.c` | body in `syscall.c` | `fs/exec.c` (later) |
| fd table, fs context, pipes | `fs/file.c`, `fs/fs_struct.c`, `fs/pipe.c` | same names under `kernel/fs/` | `fs/` |
| VFS core | `fs/namei.c dcache.c open.c read_write.c stat.c attr.c super.c filesystems.c readdir.c` | `kernel/fs/vfs.c` | `fs/vfs.c`; later split |
| ext2 | `fs/ext2/` | `kernel/fs/ext2/ext2.c` | `fs/ext2/ext2.c` |
| Block layer | `block/`, `include/linux/blkdev.h` | `kernel/block/blkdev.h` | `include/aether/blkdev.h` |
| GPT | `block/partitions/efi.c` | `kernel/block/gpt.c` | `block/partitions/efi.c` |
| ACPI | `drivers/acpi/`, `arch/x86/kernel/acpi/boot.c` (MADT), `drivers/acpi/sleep.c`, `arch/x86/kernel/reboot.c` | `drivers/acpi/acpi.c` | `drivers/acpi/acpi.c`; later split |
| AHCI | `drivers/ata/ahci.c` | `drivers/ata/ahci.c` | `drivers/ata/ahci.c` |
| NVMe | `drivers/nvme/host/{core,pci}.c` | `drivers/nvme/nvme.c` | `drivers/nvme/host/nvme.c` |
| xHCI | `drivers/usb/host/xhci.c`, `xhci.h` | `drivers/usb/xhci.c` | `drivers/usb/host/` |
| USB storage | `drivers/usb/storage/` | `drivers/usb/storage/usb_msc.c` | unchanged |
| USB HID keyboard | `drivers/hid/usbhid/` (`usbkbd.c`) | `drivers/usb/hid/usb_hid.c` | `drivers/hid/usbhid/usb_hid.c` |
| PS/2 keyboard | `drivers/input/serio/i8042.c`, `drivers/input/keyboard/atkbd.c` | `drivers/input/ps2kbd.c` | `drivers/input/keyboard/ps2kbd.c` |
| Input core | `drivers/input/input.c` | same | `drivers/input/input.c` |
| Serial | `drivers/tty/serial/` (8250) | `drivers/tty/serial.c` | `drivers/tty/serial/serial.c` |
| Console tty | `drivers/tty/tty_io.c`, `n_tty.c` | `drivers/tty/console.c` | `drivers/tty/console.c` |
| Framebuffer | `drivers/video/fbdev/efifb.c` | `drivers/video/fb.c` | `drivers/video/fbdev/efifb.c` |
| e1000 | `drivers/net/ethernet/intel/e1000/` | `drivers/net/e1000.c` | `drivers/net/ethernet/intel/e1000/e1000.c` |
| RAM block device | `drivers/block/brd.c` | `drivers/block/ramblk.c` | `drivers/block/ramblk.c` |
| Socket layer | `net/socket.c` | `net/core/socket.c` | `net/socket.c` |
| Ethernet | `net/ethernet/eth.c` | `net/core/eth.c` | `net/ethernet/eth.c` |
| NIC core | `net/core/dev.c` | `net/core/{nic,net}.c` | `net/core/` (names kept) |
| IPv4 protocols | `net/ipv4/{arp,icmp,tcp,udp,ip_input,ip_output}.c`; in-kernel DHCP only in `ipconfig.c`; no in-kernel DNS resolver for user space (`net/dns_resolver/` is an upcall) | `net/ipv4/*.c` | `net/ipv4/` (names kept) |
| `string` | `lib/string.c` | `kernel/lib/string.c` | `lib/string.c` |
| `checksum` | `lib/checksum.c` | `kernel/lib/checksum.c` | `lib/checksum.c` |
| Fonts | `lib/fonts/font_8x16.c` | `kernel/gui/font8x16.c` | `lib/fonts/font_8x16.c` |
| Alignment helpers | `include/linux/align.h` | `include/util/math_util.h` | `include/aether/align.h` |
| Unit-test framework | `lib/kunit/` (`test.c`, `executor.c`), `include/kunit/test.h`; tests beside code (`lib/string_kunit.c`, `fs/tests/`, `mm/dmapool_test.c`) | `kernel/test/` | `lib/ktest/`, `include/aether/ktest/`, per-subsystem `tests/` |
| Boot-in-VM harness | `tools/testing/ktest/ktest.pl` | `scripts/test-*-qemu.sh` | stays in `scripts/` (decision D17) |
| Minimal libc and its tests | `tools/include/nolibc/`, `tools/testing/selftests/nolibc/nolibc-test.c` | `user/libc/`, `tools/stdio-selftest.c` | `user/libc/` stays; `tools/testing/selftests/libc/stdio-selftest.c` |
| Build-time host programs | `scripts/*.c` (`sorttable.c`, `sign-file.c`, `kallsyms.c`) | `tools/mkpasswd.c` | `scripts/mkpasswd.c` |
| Embedding user images in the kernel | `usr/initramfs_data.S` | `user/*/..._blob.asm` | `usr/hello_blob.asm`, `usr/shell_blob.asm` |
| Documentation | `Documentation/` | `docs/` | `docs/` (decision D10) |

### 2.2 Proposed tree

This is the tree after stages M0–M8. The later split track (§4.3) changes
files inside these directories, not the directories themselves.

```
AetherOS/
├── Makefile                        single explicit Makefile (decision D19)
├── README.md  LICENSE
├── docs/                           (Linux: Documentation/ — decision D10)
├── arch/
│   └── x86/
│       ├── boot/
│       │   ├── efi/                UEFI loader → build/BOOTX64.EFI
│       │   │   ├── main.c platform.c elf.c paging.c
│       │   │   ├── efi.h  loader.h string.h       (private)
│       │   │   └── loader.lds
│       │   └── mkiso.sh            (Linux: arch/x86/boot/genimage.sh)
│       ├── entry/
│       │   ├── entry_64.asm            exception/IRQ stubs (interrupts.asm)
│       │   ├── entry_64_syscall.asm    SYSCALL entry (syscall_entry.asm)
│       │   └── entry_64_switch.asm     timer/yield entry, switch,
│       │                               ret-from-fork, idle (sched_asm.asm)
│       ├── include/
│       │   ├── asm/                apic.h bootinfo.h cpu.h gdt.h idt.h io.h
│       │   │                       io_apic.h nmi_probe.h process.h smp.h
│       │   │                       syscall.h tlbflush.h tss.h vmm.h
│       │   └── uapi/asm/           unistd.h (syscall numbers, M8)
│       ├── kernel/
│       │   ├── head_64.asm         (entry.asm)
│       │   ├── vmlinux.lds         (kernel/linker.ld)
│       │   ├── apic/apic.c  apic/io_apic.c
│       │   ├── cpu/common.c        (cpu.c)
│       │   ├── gdt.c gdt_load.asm idt.c tss.c
│       │   ├── nmi_probe.c process.c smpboot.c
│       │   └── tests/              vmm_ktest.c
│       ├── lib/usercopy_64.c       (mm/uaccess.c)
│       ├── mm/                     tlb.c tlb_isr.asm vmm.c
│       └── realmode/
│           ├── rm/trampoline_64.asm    (smp_trampoline.asm)
│           └── rmpiggy.asm             (smp_trampoline_blob.asm)
├── block/
│   ├── partitions/efi.c            (gpt.c)
│   └── tests/gpt_ktest.c
├── drivers/
│   ├── acpi/acpi.c
│   ├── ata/ahci.c
│   ├── block/ramblk.c ramblk.h tests/ramblk_ktest.c
│   ├── hid/usbhid/usb_hid.c
│   ├── input/input.c
│   ├── input/keyboard/ps2kbd.c ps2kbd_isr.asm
│   ├── net/ethernet/intel/e1000/e1000.c
│   ├── nvme/host/nvme.c
│   ├── pci/pci.c
│   ├── tty/console.c
│   ├── tty/serial/serial.c
│   ├── usb/host/xhci.c xhci.h
│   ├── usb/storage/usb_msc.c
│   └── video/fbdev/efifb.c         (fb.c)
├── fs/
│   ├── binfmt_elf.c (exec.c)  file.c  fs_struct.c  pipe.c  vfs.c
│   ├── ext2/ext2.c  ext2/tests/ext2oracle_ktest.c
│   └── tests/                      cache dcache vfs vfsperm pipe _ktest.c
├── gui/                            AetherOS kernel GUI (no Linux counterpart)
│   ├── desktop.c  window.c window.h  fb_draw.c
├── include/
│   ├── aether/                     shared, arch-independent internal headers
│   │   ├── *.h                     (§3.6)
│   │   ├── gui/   desktop.h fb_draw.h
│   │   ├── ktest/ ktest.h suites.h
│   │   ├── net/   arp.h checksum.h dhcp.h dns.h eth.h ip.h sock.h tcp.h
│   │   ├── sched/ task.h
│   │   └── usb/   hid.h storage.h
│   └── uapi/
│       └── aether/                 kernel–user-space ABI
│           errno.h fcntl.h in.h mman.h reboot.h socket.h stat.h wait.h
├── init/main.c
├── kernel/
│   ├── cred.c exit.c fork.c panic.c pid.c sys.c (syscall.c)
│   ├── dma/direct.c                (mm/dma.c)
│   ├── locking/mutex.c spinlock.c
│   ├── sched/core.c                (+ private sched.h once one exists)
│   ├── sched/tests/sched_ktest.c
│   ├── trace/ktrace.c
│   └── tests/                      cred proc userspace _ktest.c
├── lib/
│   ├── checksum.c string.c
│   ├── fonts/font_8x16.c           (gui/font8x16.c)
│   ├── ktest/ktest.c executor.c    (test/ktest.c, test/tests.c)
│   └── tests/string_ktest.c
├── mm/
│   ├── filemap.c (pagecache.c)  heap.c  internal.h (pmm_internal.h)
│   ├── mm.c  page.c  page_alloc.c (buddy.c)  pmm.c  vmalloc.c
│   └── tests/                      pmm buddy mm heap allocators _ktest.c
├── net/
│   ├── socket.c                    (net/core/socket.c)
│   ├── core/net.c nic.c
│   ├── ethernet/eth.c
│   └── ipv4/arp.c dhcp.c dns.c icmp.c icmp.h ipv4.c tcp.c udp.c udp.h
├── scripts/                        check-deps.sh gdb-qemu.sh make-disk.sh
│                                   make-usb.sh run-qemu.sh test-boot-qemu.sh
│                                   test-userland-qemu.sh mkpasswd.c
├── tools/
│   └── testing/selftests/libc/stdio-selftest.c
├── user/                           AetherOS base system (unchanged layout)
│   ├── libc/{include,src}/  bin/  shell/  hello/
└── usr/                            kernel objects embedding user images
    ├── hello_blob.asm  shell_blob.asm
```

Things that intentionally do not change: the build artifact paths
(`build/kernel/kernel.elf`, `build/boot/bootloader.so`, `build/BOOTX64.EFI`,
`build/{hello,shell}.elf`, `build/bin/*.elf`, `build/smp_trampoline.bin`,
`build/mkpasswd`, `build/stdio-selftest`, `build/{disk,usb}.img`,
`build/os.iso`), the ESP layout (`EFI/BOOT/BOOTX64.EFI`, `EFI/OS/KERNEL.ELF`),
and every symbol name. The release workflow, the image scripts, and the
`incbin` directives all depend on these.

### 2.3 Where AetherOS-specific components live, and why

Each placement below is decided by two questions: which subsystem owns the
code, and who uses it.

- **UEFI loader → `arch/x86/boot/efi/`.**
  - Owner: the x86 boot path. It builds x86-64 4-level page tables
    (`paging.c`), sets up the higher-half layout the x86 kernel expects, and is
    emitted as `BOOTX64.EFI`.
  - Users: only the x86 kernel, through the handoff in `asm/bootinfo.h`.
  - Linux's EFI code in `drivers/firmware/efi/libstub/` is a stub linked into
    the kernel image and shared by several architectures. AetherOS's loader is
    a separate program for one architecture, so `arch/x86/boot/` is the closer
    match.
  - If a second architecture arrives, the architecture-neutral parts
    (`main.c`'s flow, `platform.c`, `elf.c`) can move to a shared loader
    directory under `drivers/firmware/efi/`, leaving `paging.c` in
    `arch/<arch>/boot/efi/` (decision D5).
  - The directory is named `efi`, Linux's spelling, rather than `uefi`.
- **Kernel GUI → top-level `gui/`.**
  - Owner: a kernel subsystem that runs as a kernel thread and consumes the
    framebuffer, input, and network status.
  - Linux has no kernel desktop. Its closest relatives (fbcon in
    `drivers/video/fbdev/core/`, DRM clients) are consoles, not GUIs.
  - Putting it under `drivers/` would call a consumer a driver. A top-level
    directory follows Linux's pattern for whole subsystems (`sound/`, `virt/`,
    `security/`) and keeps the AetherOS feature visible.
  - The font is a generic data table, used today only by the GUI, so it goes to
    `lib/fonts/` (Linux's exact place) with `include/aether/font.h`.
    `fb_draw.c` stays inside `gui/` because the GUI is its only user.
- **User space → `user/`, unchanged.**
  - Linux ships no base system (`tools/` holds developer tools; `samples/`
    holds examples). AetherOS's libc, shell, and `/bin` are a product
    component, not kernel code.
  - The only change is in M8: tinylibc headers stop duplicating ABI constants
    and include `include/uapi/aether/` instead, which is how glibc consumes
    Linux's exported uapi headers.
- **Embedded user images → `usr/`.**
  - `hello_blob.asm` and `shell_blob.asm` are kernel objects: they are linked
    into `kernel.elf`, and `init/main.c` and the process tests use them.
    Nothing in user space uses them.
  - Linux keeps the same thing, a user payload embedded in the kernel, at
    `usr/initramfs_data.S`.
  - Leaving them in `user/` mixes kernel objects into the user tree. An
    alternative is `init/` (decision D11).
- **Image-building tools.**
  - `mkiso.sh` produces the x86 UEFI ISO, so it moves to `arch/x86/boot/`
    (Linux: `arch/x86/boot/genimage.sh` behind `make isoimage`).
  - `make-disk.sh` builds the root filesystem image and stays in `scripts/`.
  - `make-usb.sh` both builds an x86 boot disk (GPT, ESP, FAT32) and fills the
    root filesystem, repeating code from `make-disk.sh`. It stays in `scripts/`
    until the split described in §4.3.
  - `run-qemu.sh`, `gdb-qemu.sh`, and `check-deps.sh` are developer helpers and
    stay in `scripts/` (Linux: `scripts/gdb/`, `scripts/decode_stacktrace.sh`).
- **Host programs.**
  - `mkpasswd.c` is a build-time host program that image generation needs. That
    puts it in `scripts/`, by Linux convention (`scripts/sorttable.c`,
    `scripts/sign-file.c`).
  - `stdio-selftest.c` tests tinylibc on the host. That is Linux's
    `tools/testing/selftests/nolibc/` pattern, so it goes to
    `tools/testing/selftests/libc/`.
- **In-kernel tests.**
  - The framework and runner move to `lib/ktest/`, mirroring `lib/kunit/test.c`
    and `executor.c`. The headers go to `include/aether/ktest/`. Linux uses
    `include/kunit/`; `include/aether/` is used here to keep one internal
    namespace (decision D8).
  - The suites move beside the code they test, as `<subsys>/tests/*_ktest.c`.
    This follows Linux's `fs/tests/` and `*_kunit.c` placement. Because test
    users then live inside their subsystem, some headers become private (for
    example `drivers/block/ramblk.h`).
- **ktrace → `kernel/trace/`.** It records scheduler and mutex events in
  production code and is only dumped from tests. Owner: core kernel. Users:
  `kernel/locking/`, `kernel/sched/`, `kernel/exit.c`, and the tests.

### 2.4 Intentional differences from Linux

1. **`arch/x86` holds only 64-bit code.** The directory name follows Linux,
   which merged i386 and x86_64 into `arch/x86` in 2.6.24. Files with a 64-bit
   counterpart in Linux use the `_64` suffix (`head_64`, `entry_64`,
   `usercopy_64`, `trampoline_64`), so a future 32-bit or compat path has
   somewhere to go.
2. **NASM `.asm` instead of GAS `.S`.** Changing assembler syntax is a rewrite,
   not a move. Object names come from the source basename (`%.asm` and `%.c`
   both build to `%.o`), so an `.asm` file and a `.c` file in one directory
   must never share a basename. That is why the syscall stub is
   `entry_64_syscall.asm` rather than `syscall_64.asm`: a later
   `syscall_64.c` table would collide with it.
3. **One explicit Makefile, no Kbuild or Kconfig.** The ordered
   `KERNEL_C_SRCS` list is what makes the byte-for-byte check possible during
   the migration. Per-directory `obj-y` fragments are an option for later
   (decision D19).
4. **Basename policy.**
   - A `.c` file takes its Linux basename only when it maps one-to-one onto a
     Linux file: `buddy.c→page_alloc.c`, `exec.c→binfmt_elf.c`,
     `gpt.c→partitions/efi.c`, `fb.c→efifb.c`, `smp.c→smpboot.c`,
     `entry.asm→head_64.asm`.
   - Mixed files keep their AetherOS name (`vfs.c`, `mm.c`, `pmm.c`, `heap.c`,
     `nic.c`) until they are split.
   - A header takes a Linux name when the API it exports already uses Linux
     names: `heap.h→slab.h` (it exports `kmalloc` and `kmem_cache_*`),
     `file.h→fdtable.h`, `exec.h→binfmts.h`, `vfs.h→fs.h`,
     `tlb.h→tlbflush.h`.

   See decision D9.
5. **In-kernel DHCP and DNS.** Linux does DHCP in the kernel only for root
   over NFS (`net/ipv4/ipconfig.c`) and leaves DNS to user space. AetherOS
   exposes `SYS_DNS` (602) as ABI, so `dns.c` stays in `net/ipv4/`
   (decision D15).
6. **`docs/` instead of `Documentation/`.** Links from the README and other
   docs, and the release workflow's `paths-ignore: docs/**`, depend on the
   name (decision D10).
7. **Tests are always built in and run at boot** (there is no Kconfig).
   `test-boot-qemu.sh` checks the ktest summary line.

---

## 3. Header placement and include conventions

### 3.1 Placement rules

| # | Rule | Location | Linux precedent |
|---|---|---|---|
| H1 | A header that defines anything crossing the syscall boundary (numbers, flags, struct layouts, errno values) is ABI | `include/uapi/aether/`; `arch/x86/include/uapi/asm/` if x86-specific (syscall numbers, register layouts) | `include/uapi/linux/`, `arch/x86/include/uapi/asm/` |
| H2 | An x86-specific internal header | `arch/x86/include/asm/` | `arch/x86/include/asm/` |
| H3 | An architecture-independent header used by more than one top-level subsystem, or by the loader | `include/aether/` | `include/linux/` |
| H4 | A header shared between subdirectories of one subsystem family (`net/core`↔`net/ipv4`, the GUI, the USB class drivers, ktest) | `include/aether/<family>/` | `include/net/`, `include/linux/usb/`, `include/kunit/` |
| H5 | A header whose users all live in one directory | Beside the implementation, included as `"name.h"`. Private headers shared across one subsystem's files are named `internal.h` | `mm/internal.h`, `fs/internal.h`, `kernel/sched/sched.h`, `drivers/usb/host/xhci.h` |
| H6 | A header included by both the loader and the kernel must be self-contained: only `<stdint.h>`/`<stddef.h>`/`<stdbool.h>` and other self-contained headers, no kernel types, no functions other than `static inline` with no dependencies | `arch/x86/include/asm/bootinfo.h`, `include/aether/{align,elf,efi}.h` | `include/linux/efi.h` is shared by libstub and the kernel |
| H7 | uapi headers contain only constants, fixed-width types from `<stdint.h>`, and struct layouts. No prototypes, no inline functions, nothing that depends on kernel headers. Every struct gets a `_Static_assert` on its size | `include/uapi/…` | Checked by `scripts/headers_install.sh` / `check-uapi.sh` |
| H8 | When an internal header and a uapi header share a name, the internal one includes the uapi one with an explicit `<uapi/aether/x.h>` and adds the kernel-only parts | `include/aether/x.h` → `<uapi/aether/x.h>` | `include/linux/stat.h` and `include/linux/socket.h` both `#include <uapi/linux/…>` |
| H9 | User space never sees `include/aether/` or `asm/` | User and host builds get only the `uapi` directories | `make headers_install` exports only `uapi` |

A header that would be private except for one caller elsewhere is placed by
H3 until that caller goes away. §4.3 lists those that are expected to become
private later (`ps2kbd.h`, `e1000.h`, `ahci.h`, `nvme.h`, `usb/storage.h`,
`gui/fb_draw.h`, `pipe_fs_i.h`).

### 3.2 Include style

- **Shared headers use angle brackets with a namespace:** `#include
  <aether/spinlock.h>`, `#include <asm/apic.h>`, `#include <aether/net/tcp.h>`.
  Private headers use quotes and no directory: `#include "internal.h"`,
  `#include "xhci.h"`. Relative climbs such as `"../core/eth.h"` are not
  allowed; a header shared like that belongs under H4.
- **Include order**, as in Linux:
  1. `<aether/…>`
  2. `<asm/…>`
  3. `<uapi/…>`, only from wrapper headers (H8)
  4. private `"…"`

  Freestanding compiler headers (`<stdint.h>` and friends) go first, as they
  do today.
- **Header guards:** `_AETHER_<NAME>_H` (for example `_AETHER_NET_TCP_H`),
  `_ASM_X86_<NAME>_H`, `_UAPI_AETHER_<NAME>_H` and `_UAPI_ASM_X86_<NAME>_H`,
  and `<SUBSYS>_<NAME>_H` for private headers. These match Linux's
  `_LINUX_*`, `_ASM_X86_*`, and `_UAPI_LINUX_*`. Today's
  `KERNEL_<PATH>_H` guards are renamed in M7 together with the moves.

### 3.3 Compiler include paths

| Consumer | Today | Final (after M7/M8) | Linux v6.12 (`Makefile` `LINUXINCLUDE`/`USERINCLUDE`) |
|---|---|---|---|
| Kernel | `-Iinclude -Ikernel` | `-Iarch/x86/include -Iinclude -Iarch/x86/include/uapi -Iinclude/uapi` | `-Iarch/$(SRCARCH)/include … -Iinclude -Iarch/$(SRCARCH)/include/uapi -Iinclude/uapi` |
| UEFI loader | `-Iinclude` | the same four as the kernel (it may use only H6 headers) | libstub builds with `LINUXINCLUDE` |
| User programs and tinylibc | `-Iuser/libc/include` | `-Iuser/libc/include -Iinclude/uapi -Iarch/x86/include/uapi` | glibc and nolibc build against exported uapi headers |
| `mkpasswd` (host) | `-iquote user/libc/include` | unchanged; it uses no ABI headers | — |
| `stdio-selftest` (host) | `-I user/libc/include` | add `-I include/uapi -I arch/x86/include/uapi` (M8), because tinylibc's `unistd.h` will include `<aether/fcntl.h>` | — |
| Editor (`.vscode/settings.json`) | `include`, `kernel`, `user/libc/include` | the kernel paths above plus `user/libc/include` | — |

During the migration, `-I.` (repository root) is added next to `-Ikernel`
(M1–M6). Because of that, `#include "fs/vfs.h"` keeps resolving after
`kernel/fs/` moves to `fs/`, so stage M1 needs no include edits at all. M7
removes both `-I.` and `-Ikernel`; from then on, every quoted include that
contains a `/` is a build error (§5, M7 check).

### 3.4 Review of `include/os/` and `include/util/`

#### `include/os/bootinfo.h`: the bootloader–kernel interface

- **Producer:** `arch/x86/boot/efi/` (through `loader.h`).
- **Consumers:**
  - `init/main.c` (`validate_boot_info`, summary)
  - `mm/pmm.{c,h}` (UEFI memory map)
  - `mm/page.{c,h}`
  - `mm/vmm.h` (`vmm_init`)
  - `drivers/video/fb.h` (framebuffer)
  - `gui/fb_draw.c`
- **No user-space consumer**, so it is not uapi. Linux exports
  `arch/x86/include/uapi/asm/bootparam.h` only because out-of-tree bootloaders
  such as GRUB build against it. AetherOS's only producer is in this tree.

The header mixes four kinds of content. Each part goes to its own place:

| Part | Content | Destination | Linux counterpart |
|---|---|---|---|
| Handoff protocol | `OS_BOOTINFO_MAGIC`, `OS_BOOTINFO_VERSION`, `struct os_boot_info`, `struct os_framebuffer_info`, `enum os_framebuffer_format` | `arch/x86/include/asm/bootinfo.h` (H2+H6) | `arch/x86/include/uapi/asm/bootparam.h` (`struct boot_params`) |
| x86-64 address-space layout | `OS_KERNEL_VMA_BASE`, `OS_KERNEL_LMA_BASE`, `OS_DIRECT_MAP_BASE`, `OS_EARLY_DIRECT_MAP_SIZE` | `arch/x86/include/asm/page_64_types.h` | `__START_KERNEL_map`, `__PAGE_OFFSET_BASE_L4` in the same file |
| Page size | `OS_PAGE_SIZE` | `arch/x86/include/asm/page_types.h` | `PAGE_SIZE` |
| UEFI specification types | `struct os_uefi_memory_descriptor`, `enum os_uefi_memory_type` | `include/aether/efi.h` (H3+H6); the loader's `efi.h` may include it to drop its own duplicate `EFI_LOADER_DATA` | `include/linux/efi.h` (`efi_memory_desc_t`) |

Why the protocol goes under `arch/x86` rather than `include/aether/`
(decision D4): several fields have x86 meaning.

- `page_table_root` is a CR3 value.
- `direct_map_base` and `direct_map_size` describe the PML4 direct map.
- `kernel_virt_*` assume `-mcmodel=kernel`.

A second architecture would define its own handoff, as Linux's arm64 does
with EFI and DT instead of `boot_params`.

Rules for this interface:

- It is versioned. Changing the layout bumps `OS_BOOTINFO_VERSION`, because
  `KERNEL.ELF` and `BOOTX64.EFI` can be updated separately on an ESP.
- Add `_Static_assert`s on `sizeof(struct os_boot_info)` and on the field
  offsets.
- The `os_`/`OS_` names are kept when the header moves. Renaming them to
  `aether_` is cosmetic and gets its own commit (decision D4).
- `arch/x86/kernel/vmlinux.lds` repeats the VMA and LMA values. Removing the
  copy requires preprocessing the script with cpp, as Linux does with
  `vmlinux.lds.S` (decision D13).

Later, generic consumers stop including the protocol header. A setup step
(`arch/x86/kernel/setup.c`, the Linux `setup_arch` counterpart) converts it
into generic structures: memory ranges for `mm/` (a `memblock` counterpart)
and a framebuffer description for `fb` and `gui` (a `screen_info`
counterpart). That is §4.3 item S5.

#### `include/os/elf64.h`

- Users: the loader (`validate_kernel_elf`, `load_kernel_segments`),
  `fs/binfmt_elf.c` (now `fs/exec.c`), and the userspace test suite.
- The ELF format comes from the System V gABI and the psABI, not from
  AetherOS, and nothing in user space includes it.
- Destination: `include/aether/elf.h` (H3+H6).
- Linux keeps the format in `include/uapi/linux/elf.h` because user tools use
  it. Promote this header to uapi only if a user program needs it (for
  example a `readelf`).
- The machine-specific acceptance test (`EM_X86_64`, `ELFCLASS64`) later
  moves to `arch/x86/include/asm/elf.h` (`elf_check_arch`).

#### `include/os/socket.h`: which parts are user-space ABI

It defines `AF_INET`, `SOCK_STREAM`, `SOCK_DGRAM`, `IPPROTO_TCP`,
`IPPROTO_UDP`, and `struct sockaddr_in`. All six cross the syscall boundary:

- `sys_socket(domain, type, proto)` compares its arguments against them.
- `sys_connect` copies a `struct sockaddr_in` of the given `addrlen` in from
  user space.
- `user/libc/include/sys/socket.h` defines the same values again.

**So the whole file is ABI.** It is split the way Linux groups the
definitions:

| Item | Destination | Linux v6.12 |
|---|---|---|
| `AF_INET`, `SOCK_STREAM`, `SOCK_DGRAM` (and a `sa_family_t`-style typedef later) | `include/uapi/aether/socket.h` | `AF_INET` is in `include/linux/socket.h` and `SOCK_STREAM` in `include/linux/net.h`. Both are **non-uapi** because glibc defines them itself. tinylibc has no separate source for them, so AetherOS puts them in uapi |
| `IPPROTO_TCP`, `IPPROTO_UDP`, `struct sockaddr_in` (16 bytes, `sin_port`/`sin_addr` big-endian) | `include/uapi/aether/in.h` | `include/uapi/linux/in.h` |

**Not ABI. These stay in tinylibc:**

- `htons`, `ntohs`, `htonl`, `ntohl` (C library helpers; they could later move
  to `<arpa/inet.h>`).
- The `socket()`, `connect()`, `send()`, and `recv()` prototypes.
- `dns_resolve()`, a libc wrapper around `SYS_DNS`.

**Kernel-internal, never exported:** `MAX_SOCKETS` and the socket table in
`include/aether/net/sock.h` (from `net/core/socket.h`).

#### `include/util/math_util.h`

`align_up` and `align_down` are used by the loader (`elf.c`, `paging.c`,
`platform.c`) and by `fs/exec.c`. Destination: `include/aether/align.h`
(H3+H6), Linux's `include/linux/align.h` (`ALIGN`, `ALIGN_DOWN`). The
function names are kept.

#### `include/util/mem_util.h`

`mem_set` and `mem_copy` are used only by the loader (`elf.c`,
`platform.c`). The header's own comment says the kernel does not call them.
Destination: private `arch/x86/boot/efi/string.h` (H5). Linux's boot code also
has private string routines (`arch/x86/boot/string.c`,
`drivers/firmware/efi/libstub/string.c`). With this move, `include/util/` goes
away.

### 3.5 ABI that is currently duplicated or implicit (target of stage M8)

| ABI item | Kernel side today | User side today | Destination | Linux v6.12 |
|---|---|---|---|---|
| Syscall numbers (Linux x86-64 numbers plus AetherOS-private 500–503 and 600–605) | `SYS_*` `#define`s in `kernel/syscall/syscall.c`; `SYS_MSYNC`/`SYS_MINCORE` defined mid-file; reboot is a literal `case 169` | Literal numbers in `user/libc/src/syscall.c` | `arch/x86/include/uapi/asm/unistd.h` (decision D12: a hand-written header or a `syscall_64.tbl` generator) | `arch/x86/entry/syscalls/syscall_64.tbl` → generated `unistd_64.h`, exported through `arch/x86/include/uapi/asm/unistd.h` |
| `struct stat` (20 bytes) and `S_IF*` | Local `packed struct stat_buf` in `sys_stat` ("must match sys/stat.h") | `user/libc/include/sys/stat.h` (not packed; the layout happens to have no padding) | `include/uapi/aether/stat.h`, no `packed`, with `_Static_assert(sizeof == 20)` | `include/uapi/linux/stat.h` (`S_IF*`), `arch/x86/include/uapi/asm/stat.h` (`struct stat`) |
| Open flags | `VFS_O_*` in `fs/vfs.h` | `O_*` in `unistd.h` | `include/uapi/aether/fcntl.h`; `VFS_O_*` become aliases or are replaced | `include/uapi/asm-generic/fcntl.h` (the same values in octal) |
| errno values | `VFS_E*` enum in `fs/vfs.h` (Linux numbers); literal `-14` (`EFAULT`) in `syscall.c` | none | `include/uapi/aether/errno.h` | `include/uapi/asm-generic/errno-base.h` |
| `WNOHANG` | `syscall.c` | `unistd.h` | `include/uapi/aether/wait.h` | `include/uapi/linux/wait.h` |
| Reboot commands | literal in the `case 169` body | `REBOOT_CMD_*` in `unistd.h` | `include/uapi/aether/reboot.h` | `include/uapi/linux/reboot.h` |
| `PROT_*`, `MAP_*` | `syscall.c` | (no wrapper yet) | `include/uapi/aether/mman.h` | `include/uapi/asm-generic/mman-common.h` |
| Text formats returned by `SYS_PS`, `SYS_LISTDIR`, `SYS_MEMINFO`, `SYS_DISKINFO` | `kernel/task/pid.c` `process_ps`, `vfs_listdir` | parsers in `user/bin/{ps,ls,free,df}.c` | Documented in the uapi header comments; no struct today | (`/proc` text formats) |

### 3.6 Destination of every kernel header

The "Stage" column gives the migration stage (§5) in which the header reaches
its final place.

| Current header | Users (top-level) | Destination | Rule | Stage |
|---|---|---|---|---|
| `arch/x86_64/apic.h` | arch, input, init, mm, sched, test | `arch/x86/include/asm/apic.h` | H2 | M3 |
| `arch/x86_64/cpu.h` | arch, video, init, mm, sched, test | `asm/cpu.h` | H2 | M3 |
| `arch/x86_64/gdt.h` | arch, init | `asm/gdt.h` (later `asm/segment.h` + `asm/desc.h`) | H2 | M3 |
| `arch/x86_64/idt.h` | arch, input, init, sched | `asm/idt.h` | H2 | M3 |
| `arch/x86_64/io.h` | arch, core, acpi, tty, init, test | `asm/io.h` (later move `cpu_halt`/`cpu_cli` to `asm/irqflags.h`) | H2 | M3 |
| `arch/x86_64/ioapic.h` | arch, input, init | `asm/io_apic.h` | H2 | M3 |
| `arch/x86_64/nmi_probe.h` | arch, init, sched, test | `asm/nmi_probe.h` | H2 | M3 |
| `arch/x86_64/process.h` | arch, syscall, task | `asm/process.h` (later move `struct user_ctx` to `asm/ptrace.h`) | H2 | M3 |
| `arch/x86_64/smp.h` | arch, init, mm, sched, test | `asm/smp.h` | H2 | M3 |
| `arch/x86_64/tlb.h` | arch, init, mm | `asm/tlbflush.h` | H2 | M3 |
| `arch/x86_64/tss.h` | arch, init, sched | `asm/tss.h` | H2 | M3 |
| `mm/vmm.h` (x86 PTE bits, PML4 API) | 9 subsystems | `asm/vmm.h` (decision D3; drivers later use `__va`/`__pa` from `asm/page.h`) | H2 | M3 |
| `syscall/syscall.h` | arch, init, syscall | `asm/syscall.h` | H2 | M5 |
| `os/bootinfo.h` | loader, init, mm, video, gui | `asm/bootinfo.h` (split later, §3.4) | H2+H6 | M7 |
| `block/blkdev.h` | block, drivers, fs | `include/aether/blkdev.h` | H3 | M7 |
| `block/gpt.h` | block, fs, test | `include/aether/gpt.h` (later: on-disk format to private `block/partitions/efi.h`, API to `blkdev.h`) | H3 | M7 |
| `core/cred.h` | kernel, fs, syscall, test | `include/aether/cred.h` | H3 | M7 |
| `core/mutex.h` | kernel, fs, test | `include/aether/mutex.h` | H3 | M7 |
| `core/panic.h` | 8 subsystems | `include/aether/panic.h` | H3 | M7 |
| `core/spinlock.h` | 12 subsystems | `include/aether/spinlock.h` (asm parts later to `asm/spinlock.h`) | H3 | M7 |
| `drivers/acpi/acpi.h` | arch, acpi, init, syscall | `include/aether/acpi.h` | H3 | M7 |
| `drivers/ata/ahci.h` | ata, fs, init | `include/aether/ahci.h` (private once block registration exists) | H3 | M7 |
| `drivers/block/ramblk.h` | drivers/block, test | stays `drivers/block/ramblk.h` (private once its test moves in M6) | H5 | M6 |
| `drivers/input/input.h` | input, tty, usb, syscall | `include/aether/input.h` | H3 | M7 |
| `drivers/input/ps2kbd.h` | input, gui, init | `include/aether/ps2kbd.h` (private once the GUI uses `input.h`) | H3 | M7 |
| `drivers/net/e1000.h` | drivers/net, net | `include/aether/e1000.h` (private once NIC registration exists) | H3 | M7 |
| `drivers/nvme/nvme.h` | nvme, fs, init | `include/aether/nvme.h` | H3 | M7 |
| `drivers/pci/pci.h` | ata, net, nvme, pci, usb | `include/aether/pci.h` | H3 | M7 |
| `drivers/tty/console.h` | tty, syscall, task | `include/aether/console.h` | H3 | M7 |
| `drivers/tty/serial.h` | 15 subsystems | `include/aether/serial.h` (a `printk.h` facade later, decision D20) | H3 | M7 |
| `drivers/usb/hid/usb_hid.h` | usb, init | `include/aether/usb/hid.h` | H4 | M7 |
| `drivers/usb/storage/usb_msc.h` | usb, fs, init | `include/aether/usb/storage.h` | H4 | M7 |
| `drivers/usb/xhci.h` | usb only | `drivers/usb/host/xhci.h` | H5 | M2 |
| `drivers/video/fb.h` | video, init | `include/aether/fb.h` | H3 | M7 |
| `fs/exec.h` | fs, syscall, task, test | `include/aether/binfmts.h` | H3 | M7 |
| `fs/ext2/ext2.h` (only `ext2_init`) | ext2, init, test | `include/aether/ext2_fs.h` | H3 | M7 |
| `fs/file.h` | fs, syscall, task, test | `include/aether/fdtable.h` | H3 | M7 |
| `fs/fs_struct.h` | fs, task | `include/aether/fs_struct.h` | H3 | M7 |
| `fs/pagecache/pagecache.h` | fs, ext2, mm, syscall, test | `include/aether/pagemap.h` | H3 | M7 |
| `fs/pipe.h` | fs, syscall, test | `include/aether/pipe_fs_i.h` (private once `sys_pipe` moves into `fs/pipe.c`) | H3 | M7 |
| `fs/vfs.h` | 8 subsystems | `include/aether/fs.h` (`VFS_E*`/`VFS_O_*` wrap uapi in M8) | H3/H8 | M7 |
| `gui/desktop.h` | gui, init | `include/aether/gui/desktop.h` | H4 | M7 |
| `gui/fb_draw.h` | gui, init | `include/aether/gui/fb_draw.h` (private once `desktop_init` calls `fb_draw_init`) | H4 | M7 |
| `gui/font8x16.h` | gui (lib after the move) | `include/aether/font.h` | H3 | M7 |
| `gui/window.h` | gui only | `gui/window.h` | H5 | — |
| `lib/checksum.h` | lib, net | `include/aether/net/checksum.h` | H4 | M7 |
| `lib/string.h` | 14 subsystems | `include/aether/string.h` | H3 | M7 |
| `mm/dma.h` | drivers, mm, test | `include/aether/dma-mapping.h` | H3 | M7 |
| `mm/heap.h` | 12 subsystems | `include/aether/slab.h` | H3 | M7 |
| `mm/mm.h` | 8 subsystems | `include/aether/mm.h` (later move `mm_switch` to `asm/mmu_context.h` and `MM_USER_TOP` to `asm/page_64_types.h`) | H3 | M7 |
| `mm/page.h` | fs, init, mm, test | `include/aether/page.h` (later merge into `mm_types.h`/`mm.h`) | H3 | M7 |
| `mm/pmm.h` | 10 subsystems | `include/aether/pmm.h` (later split into `gfp.h` + `memblock.h`) | H3 | M7 |
| `mm/pmm_internal.h` | mm only | `mm/internal.h` | H5 | M2 |
| `mm/uaccess.h` | arch, mm, syscall, test | `include/aether/uaccess.h` (+ `asm/uaccess.h`, `asm/extable.h` later) | H3 | M7 |
| `mm/vmalloc.h` | 9 subsystems | `include/aether/vmalloc.h` | H3 | M7 |
| `net/core/eth.h` | net/core, net/ipv4 | `include/aether/net/eth.h` | H4 | M7 |
| `net/core/net.h` | init, net | `include/aether/net.h` | H3 | M7 |
| `net/core/nic.h` | drivers/net, net | `include/aether/netdevice.h` | H3 | M7 |
| `net/core/socket.h` | net, syscall, test | `include/aether/net/sock.h` | H4 | M7 |
| `net/ipv4/arp.h`, `dhcp.h`, `tcp.h` | net/core, net/ipv4 | `include/aether/net/{arp,dhcp,tcp}.h` | H4 | M7 |
| `net/ipv4/dns.h` | net, syscall | `include/aether/net/dns.h` | H4 | M7 |
| `net/ipv4/ipv4.h` | gui, net | `include/aether/net/ip.h` | H4 | M7 |
| `net/ipv4/icmp.h`, `udp.h` | net/ipv4 only | stay private in `net/ipv4/` | H5 | — |
| `sched/sched.h` | 12 subsystems | `include/aether/sched.h` (`SCHED_YIELD` later to `asm/`) | H3 | M7 |
| `task/task.h` | 12 subsystems | `include/aether/sched/task.h` (§5.11) | H3 | M7 |
| `test/ktest.h` | tests | `include/aether/ktest/ktest.h` | H4 | M6 |
| `test/tests.h` | init, tests | `include/aether/ktest/suites.h` | H4 | M6 |
| `test/ktrace.h` | kernel, sched, tests | `include/aether/ktrace.h` | H3 | M5 |
| `os/elf64.h` | loader, fs, test | `include/aether/elf.h` | H3+H6 | M7 |
| `os/socket.h` | syscall (and duplicated in libc) | `include/uapi/aether/socket.h` + `in.h` | H1 | M7 (move), M8 (libc uses it) |
| `util/math_util.h` | loader, fs | `include/aether/align.h` | H3+H6 | M7 |
| `util/mem_util.h` | loader only | `arch/x86/boot/efi/string.h` | H5 | M7 |
| `boot/x86_64/uefi/efi.h`, `loader.h` | loader only | `arch/x86/boot/efi/` | H5 | M4 |

---

## 4. Current-to-proposed path mapping

### 4.1 Directory moves and what each one affects

"Includes" counts the `#include` lines that must change if the transitional
`-I. -Ikernel` (§3.3) is in place. "M7" means the line is rewritten once, in
M7, to its final `<aether/…>` form.

| Move | Stage | Includes | Makefile | Linker scripts | Tests | Tooling and docs |
|---|---|---|---|---|---|---|
| `kernel/{init,mm,fs,block,drivers,net,lib}` → top level; `kernel/gui` → `gui/` | M1 | 0 (resolved by `-I.`) | `KERNEL_C_SRCS` and `KERNEL_ASM_SRCS` paths; `KERNEL_CFLAGS += -I.`; `format` target file list | none | none | README layout, `docs/build.md` (`clang-format -i kernel/fs/vfs.c`), `.vscode` `includePath` |
| Within subsystems: `drivers/usb/xhci.*`→`usb/host/`, `drivers/usb/hid`→`drivers/hid/usbhid`, `drivers/input/ps2kbd*`→`input/keyboard/`, `drivers/net/e1000.*`→`net/ethernet/intel/e1000/`, `drivers/nvme/*`→`nvme/host/`, `drivers/tty/serial.*`→`tty/serial/`, `drivers/video/fb.c`→`video/fbdev/efifb.c` | M2a | the headers that moved: `xhci.h` (3), `usb_hid.h` (2), `ps2kbd.h` (3), `e1000.h` (2), `nvme.h` (3), `serial.h` (44), `fb.h` (2) | source lists, including `ps2kbd_isr.asm` in `KERNEL_ASM_SRCS` | none | none | README |
| `fs/exec.c`→`fs/binfmt_elf.c`; `fs/pagecache/`→`mm/filemap.c` + header; `block/gpt.c`→`block/partitions/efi.c`; `mm/buddy.c`→`mm/page_alloc.c`; `mm/pmm_internal.h`→`mm/internal.h`; `mm/dma.c`→`kernel/dma/direct.c` | M2b | `pagecache.h` (9), `pmm_internal.h` (2), `exec.h`/`gpt.h`/`dma.h` stay where they are until M7 | source lists | none | none | README; living docs that cite `fs/pagecache/` |
| `net/core/socket.c`→`net/socket.c`; `net/core/eth.c`→`net/ethernet/eth.c` (headers stay until M7) | M2c | 0 | source lists | none | none | README |
| `kernel/arch/x86_64/*` → `arch/x86/{kernel,entry,mm,realmode,include/asm}`; `mm/vmm.c`→`arch/x86/mm/`; `mm/uaccess.c`→`arch/x86/lib/usercopy_64.c`; `kernel/linker.ld`→`arch/x86/kernel/vmlinux.lds` | M3 | `"arch/x86_64/*.h"` (67) and `"mm/vmm.h"` (36) → `<asm/*.h>` | source lists; `KERNEL_CFLAGS += -Iarch/x86/include`; `KERNEL_LDFLAGS -T`; the `kernel.elf` prerequisite; the `$(TRAMPOLINE_BIN)` source; the explicit `rmpiggy.o` target path; the comment in `USER_CFLAGS` that mentions `sched_asm.asm` | `vmlinux.lds` is moved without edits; `__extable_*` and `kernel_entry` (`.text.entry`) are unchanged | `test_vmm` and `test_userspace` include arch headers | README "Architecture notes"; `docs/mm-linux-alignment-plan.md` paths |
| `boot/x86_64/uefi/` → `arch/x86/boot/efi/`; `scripts/mkiso.sh` → `arch/x86/boot/` | M4 | 0 (loader-private quoted includes) | `BOOT_C_SRCS`; `BOOT_LDFLAGS -T …/loader.lds`; the `bootloader.so` prerequisite; **the `$(filter boot/%,$<)` flag selection** (§4.4); `iso:` recipe; `format` list | `linker.ld`→`loader.lds`, moved without edits | none | README; `docs/build.md`; `docs/build-and-run.md` |
| `kernel/core/*` → `kernel/{cred,panic}.c`, `kernel/locking/`; `kernel/task/*.c` → `kernel/`; `kernel/syscall/syscall.c` → `kernel/sys.c`; `kernel/test/ktrace.*` → `kernel/trace/` | M5 | `core/*` (60), `task/`/`sched/` (38), `syscall.h` (3), `ktrace.h` (6), most of them going straight to their final form | source lists | none | all suites include `core/` and `task/` headers | `docs/task-struct-design.md` §4 paths (superseded, §5.11); `docs/procs.md` |
| `kernel/test/` → `lib/ktest/` + `<subsys>/tests/*_ktest.c` | M6 | `ktest.h` (21), `tests.h` (13) | source lists for 21 files (link order kept) | none | every suite | `test-boot-qemu.sh` is unchanged (it reads the summary line) |
| Header placement: `include/os`, `include/util`, all cross-subsystem headers → `include/aether`, `include/uapi/aether`, `asm/`; guards renamed; `-I. -Ikernel` removed | M7 | the remaining ~400 quoted includes, rewritten by a script | the `KERNEL_CFLAGS`/`BOOT_CFLAGS` include paths (final list in §3.3) | none | yes | `.vscode`; README; living docs |
| ABI consolidation: `include/uapi/aether/*`, `arch/x86/include/uapi/asm/unistd.h`; kernel and tinylibc consume them | M8 | libc `sys/socket.h`, `sys/stat.h`, `sys/types.h`, `unistd.h`; kernel `fs.h`, `sys.c` | `USER_CFLAGS += -Iinclude/uapi -Iarch/x86/include/uapi`; the `STDIO_SELFTEST` recipe gets the same | none | `_Static_assert`s; userland test | `docs/procs.md` ABI notes |
| `user/{hello,shell}/*_blob.asm` → `usr/`; `tools/mkpasswd.c` → `scripts/`; `tools/stdio-selftest.c` → `tools/testing/selftests/libc/` | M4 (with the other tooling) | 0 | `KERNEL_ASM_SRCS`; the explicit `$(BUILD_DIR)/user/{hello,shell}/*_blob.o` rules become `$(BUILD_DIR)/usr/*_blob.o`; `$(MKPASSWD)` and `$(STDIO_SELFTEST)` sources | none | `test_proc` uses `hello_elf_*` symbols (unchanged) | `incbin "build/*.elf"` is unchanged; README "tools/" line |

### 4.2 File-level mapping

The kernel's C files are listed in Makefile link order. **That order must stay
the same** in every pure-move stage so the stripped-binary comparison holds
(§5.1).

**Architecture (`kernel/arch/x86_64/` → `arch/x86/`), stage M3**

| Current | Proposed | Notes |
|---|---|---|
| `entry.asm` | `arch/x86/kernel/head_64.asm` | `kernel_entry`, boot stack, guard page |
| `gdt.c`, `gdt_load.asm` | `arch/x86/kernel/gdt.c`, `gdt_load.asm` | Linux puts this in `cpu/common.c`; the name is kept because there is no one-to-one file |
| `idt.c` | `arch/x86/kernel/idt.c` | Mixed: IDT, traps, and the `#PF` path (S8) |
| `interrupts.asm` | `arch/x86/entry/entry_64.asm` | Includes `nmi_probe_isr` |
| `syscall_entry.asm` | `arch/x86/entry/entry_64_syscall.asm` | Basename avoids colliding with a future `syscall_64.c` |
| `sched_asm.asm` | `arch/x86/entry/entry_64_switch.asm` | `SCHED_ENTRY`, `thread_run_trampoline` (`ret_from_fork`), `sched_idle_loop` |
| `tss.c` | `arch/x86/kernel/tss.c` | |
| `cpu.c` | `arch/x86/kernel/cpu/common.c` | CR4/EFER protections, per-CPU block |
| `apic.c` | `arch/x86/kernel/apic/apic.c` | LAPIC and timer, as in Linux |
| `ioapic.c` | `arch/x86/kernel/apic/io_apic.c` | |
| `smp.c` | `arch/x86/kernel/smpboot.c` | |
| `smp_trampoline.asm` | `arch/x86/realmode/rm/trampoline_64.asm` | Built `-f bin` to `build/smp_trampoline.bin` (path unchanged) |
| `smp_trampoline_blob.asm` | `arch/x86/realmode/rmpiggy.asm` | `incbin` path unchanged |
| `tlb.c`, `tlb_isr.asm` | `arch/x86/mm/tlb.c`, `tlb_isr.asm` | The stub could fold into `entry_64.asm` later |
| `nmi_probe.c` | `arch/x86/kernel/nmi_probe.c` | AetherOS diagnostic |
| `process.c` | `arch/x86/kernel/process.c` | `copy_thread` counterpart |
| `*.h` | `arch/x86/include/asm/` (§3.6) | |
| `kernel/mm/vmm.c` | `arch/x86/mm/vmm.c` | Mixed: `init_64.c` + `pgtable.c` (S9) |
| `kernel/mm/uaccess.c` | `arch/x86/lib/usercopy_64.c` | Mixed: extable + `strncpy_from_user` (S9) |
| `kernel/linker.ld` | `arch/x86/kernel/vmlinux.lds` | |

**Boot and tooling, stage M4**

| Current | Proposed |
|---|---|
| `boot/x86_64/uefi/{main,platform,elf,paging}.c`, `efi.h`, `loader.h` | `arch/x86/boot/efi/` |
| `boot/x86_64/uefi/linker.ld` | `arch/x86/boot/efi/loader.lds` |
| `scripts/mkiso.sh` | `arch/x86/boot/mkiso.sh` |
| `user/hello/hello_blob.asm`, `user/shell/shell_blob.asm` | `usr/hello_blob.asm`, `usr/shell_blob.asm` |
| `tools/mkpasswd.c` | `scripts/mkpasswd.c` (output stays `build/mkpasswd`) |
| `tools/stdio-selftest.c` | `tools/testing/selftests/libc/stdio-selftest.c` (output stays `build/stdio-selftest`) |

**Generic subsystems, stages M1 and M2.** M1 moves only the directory; M2
moves to the Linux subpath or basename.

| Current | After M1 | After M2 |
|---|---|---|
| `kernel/init/main.c` | `init/main.c` | — |
| `kernel/drivers/acpi/acpi.c` | `drivers/acpi/acpi.c` | — |
| `kernel/block/gpt.c` | `block/gpt.c` | `block/partitions/efi.c` |
| `kernel/drivers/block/ramblk.c` | `drivers/block/ramblk.c` | — |
| `kernel/drivers/tty/console.c` | `drivers/tty/console.c` | — |
| `kernel/drivers/video/fb.c` | `drivers/video/fb.c` | `drivers/video/fbdev/efifb.c` |
| `kernel/drivers/tty/serial.c` | `drivers/tty/serial.c` | `drivers/tty/serial/serial.c` |
| `kernel/drivers/input/input.c` | `drivers/input/input.c` | — |
| `kernel/drivers/ata/ahci.c` | `drivers/ata/ahci.c` | — |
| `kernel/drivers/nvme/nvme.c` | `drivers/nvme/nvme.c` | `drivers/nvme/host/nvme.c` |
| `kernel/drivers/usb/xhci.c` | `drivers/usb/xhci.c` | `drivers/usb/host/xhci.c` |
| `kernel/drivers/usb/storage/usb_msc.c` | `drivers/usb/storage/usb_msc.c` | — |
| `kernel/drivers/usb/hid/usb_hid.c` | `drivers/usb/hid/usb_hid.c` | `drivers/hid/usbhid/usb_hid.c` |
| `kernel/drivers/net/e1000.c` | `drivers/net/e1000.c` | `drivers/net/ethernet/intel/e1000/e1000.c` |
| `kernel/drivers/pci/pci.c` | `drivers/pci/pci.c` | — |
| `kernel/drivers/input/ps2kbd.c`, `ps2kbd_isr.asm` | `drivers/input/…` | `drivers/input/keyboard/…` |
| `kernel/fs/exec.c` | `fs/exec.c` | `fs/binfmt_elf.c` |
| `kernel/fs/ext2/ext2.c` | `fs/ext2/ext2.c` | — |
| `kernel/fs/pagecache/pagecache.c` | `fs/pagecache/pagecache.c` | `mm/filemap.c` (decision D6) |
| `kernel/fs/{vfs,file,fs_struct,pipe}.c` | `fs/…` | — |
| `kernel/gui/{desktop,fb_draw,window}.c` | `gui/…` | — |
| `kernel/gui/font8x16.c` | `gui/font8x16.c` | `lib/fonts/font_8x16.c` |
| `kernel/lib/{string,checksum}.c` | `lib/…` | — |
| `kernel/mm/{heap,mm,vmalloc,page,pmm}.c` | `mm/…` | — |
| `kernel/mm/buddy.c` | `mm/buddy.c` | `mm/page_alloc.c` |
| `kernel/mm/dma.c` | `mm/dma.c` | `kernel/dma/direct.c` |
| `kernel/mm/pmm_internal.h` | `mm/pmm_internal.h` | `mm/internal.h` |
| `kernel/net/core/socket.c` | `net/core/socket.c` | `net/socket.c` |
| `kernel/net/core/eth.c` | `net/core/eth.c` | `net/ethernet/eth.c` |
| `kernel/net/core/{net,nic}.c`, `kernel/net/ipv4/*.c` | `net/…` | — |

**Core kernel, stage M5**

| Current | Proposed |
|---|---|
| `kernel/core/cred.c` | `kernel/cred.c` |
| `kernel/core/panic.c` | `kernel/panic.c` |
| `kernel/core/mutex.c` | `kernel/locking/mutex.c` |
| `kernel/core/spinlock.c` | `kernel/locking/spinlock.c` |
| `kernel/task/fork.c`, `exit.c`, `pid.c` | `kernel/fork.c`, `exit.c`, `pid.c` |
| `kernel/sched/core.c` | unchanged |
| `kernel/syscall/syscall.c` | `kernel/sys.c` (holds everything until S1) |
| `kernel/test/ktrace.c` | `kernel/trace/ktrace.c` |

**Tests, stage M6** (names are `<suite>_ktest.c`)

| Current | Proposed |
|---|---|
| `kernel/test/ktest.c` | `lib/ktest/ktest.c` (Linux `lib/kunit/test.c`) |
| `kernel/test/tests.c` | `lib/ktest/executor.c` (Linux `lib/kunit/executor.c`; `ktest_run_all`) |
| `test_pmm`, `test_buddy`, `test_mm`, `test_heap`, `test_allocators` | `mm/tests/` |
| `test_vmm` | `arch/x86/mm/tests/vmm_ktest.c` (it tests the x86 page tables, D3) |
| `test_string` | `lib/tests/string_ktest.c` (Linux: `lib/string_kunit.c`) |
| `test_sched` | `kernel/sched/tests/sched_ktest.c` |
| `test_proc`, `test_cred`, `test_userspace` | `kernel/tests/` (`userspace` runs task, exec, and ring-3 entry end to end, so `kernel/` owns it) |
| `test_vfs`, `test_vfsperm`, `test_dcache`, `test_cache`, `test_pipe` | `fs/tests/` (Linux: `fs/tests/`) |
| `test_ext2oracle` | `fs/ext2/tests/ext2oracle_ktest.c` |
| `test_gpt` | `block/tests/gpt_ktest.c` |
| `test_ramblk` | `drivers/block/tests/ramblk_ktest.c` |

### 4.3 Files with mixed responsibilities: splits that wait

None of these splits is needed for the directory migration. Each is a separate
change with its own behavioural tests, and none should be mixed into an M
stage, because that would break the byte-for-byte check.

| # | File (after migration) | Responsibilities today | Target split (Linux v6.12) | Why it can wait |
|---|---|---|---|---|
| S1 | `kernel/sys.c` (was `syscall.c`) | MSR setup; dispatch `switch`; bodies for I/O, open, stat, dirs, mmap/brk/msync/mincore, fork/exec/exit/wait/kill, uid/gid, pipe, socket, DNS, ps/meminfo/diskinfo, reboot; Ctrl+C poll | `arch/x86/kernel/cpu/common.c` (`syscall_init`); `arch/x86/entry/syscall_64.c` (table); bodies into `fs/read_write.c`, `fs/open.c`, `fs/stat.c`, `fs/namei.c`, `fs/pipe.c`, `mm/mmap.c`, `mm/msync.c`, `mm/mincore.c`, `kernel/fork.c`, `fs/exec.c`, `kernel/exit.c`, `kernel/signal.c`, `kernel/sys.c`, `kernel/reboot.c`, `net/socket.c` | The largest split. It changes symbol visibility and needs a syscall-table design (D12). Doing it after M8 lets the bodies use the uapi headers |
| S2 | `fs/vfs.c` | Filesystem registry, inode and file lifetime, path walk, dcache, open, read/write/seek, stat, chmod/chown, rename, readdir, cwd; **AHCI, NVMe, and USB-MSC `blkdev` adapters**; root-mount probe; boot I/O report | `fs/filesystems.c`, `fs/inode.c`, `fs/file_table.c`, `fs/namei.c`, `fs/dcache.c`, `fs/open.c`, `fs/read_write.c`, `fs/stat.c`, `fs/attr.c`, `fs/readdir.c`, `fs/d_path.c`; the adapters into each driver, registered with `block/`; root selection into `init/do_mounts.c` | The adapter move is what makes `ahci.h`, `nvme.h`, and `usb/storage.h` private, and it needs a registration API. It follows `docs/vfs-linux-layering-plan.md` |
| S3 | `mm/mm.c` | VMA tree, mmap/brk/unmapped-area/ASLR, mprotect, fault handling, zero page, prefault, msync, page-cache unmapping, `mm_fork` | `mm/vma.c`, `mm/mmap.c`, `mm/mprotect.c`, `mm/memory.c`, `mm/msync.c`, `mm/truncate.c`; `mm_fork` → `kernel/fork.c` (`dup_mmap`) | Tracked by `docs/mm-linux-alignment-plan.md` Phases 6–7 |
| S4 | `init/main.c` | `start_kernel` order; x86 `setup_arch` (GDT, TSS, IDT, TLB, NMI, LAPIC, IOAPIC, SMP); driver probes; `/bin/login` launch with embedded-shell fallback; vmap-reaper and GUI threads | `init/main.c` (`start_kernel`, `kernel_init`); `arch/x86/kernel/setup.c` (`setup_arch`); reaper → `mm/vmalloc.c`; GUI thread → `gui/`; driver probes → an initcall table (D21) | Changing boot order is risky. Do it as its own change, with a check that the serial-log boot sequence is unchanged |
| S5 | `asm/bootinfo.h` | Protocol, layout constants, page size, UEFI types | §3.4 table; plus setup code that converts it into generic memory-range and framebuffer structures | Needs an `mm` API for boot ranges (`memblock` counterpart) |
| S6 | `mm/filemap.c` (was `pagecache.c`) | File cache, prefetch, read/write through the cache, `block_read_full_page`, directory-block helpers used by ext2, mapping invalidation and release | `mm/filemap.c`; `fs/buffer.c` (`block_read_full_page`, `dir_block_*`); `mm/truncate.c` (`vfs_mapping_invalidate`) | Coupled with S2 |
| S7 | `arch/x86/lib/usercopy_64.c` (was `uaccess.c`) | `extable_lookup`; `copy_{from,to}_user`; `strncpy_from_user` | `arch/x86/mm/extable.c`; `arch/x86/lib/usercopy_64.c`; `lib/strncpy_from_user.c` (once a generic byte-fetch primitive exists) | Small. It can follow M3 at any time |
| S8 | `arch/x86/kernel/idt.c` | Gate installation, exception dispatch, `#PF` → `mm_fault` | `idt.c`, `traps.c`, `arch/x86/mm/fault.c` | Pure arch-internal split |
| S9 | `arch/x86/mm/vmm.c` | Boot page-table setup, direct-map hardening, PTE walk and map/unmap/protect, address-space create/destroy/switch | `arch/x86/mm/init_64.c`, `arch/x86/mm/pgtable.c` | Arch-internal |
| S10 | `drivers/acpi/acpi.c` | RSDP and table walk, MADT parse, poweroff (`_S5`), reboot (reset register) | `drivers/acpi/tables.c`; MADT → `arch/x86/kernel/acpi/boot.c`; `drivers/acpi/sleep.c`; `arch/x86/kernel/reboot.c` | `smp_init` takes `struct acpi_madt_info`; the interface stays the same |
| S11 | `drivers/pci/pci.c` | Config-space port I/O (`0xCF8`) and enumeration | `arch/x86/pci/direct.c` + `drivers/pci/pci.c` | Arch-internal port I/O |
| S12 | `drivers/input/keyboard/ps2kbd.c` (+ `ps2kbd_isr.asm`) | i8042 controller, scancode decoding, a private ISR stub | `drivers/input/serio/i8042.c`, `drivers/input/keyboard/atkbd.c`; the stub moves into a generic IRQ entry in `arch/x86/entry/entry_64.asm` | Needs an IRQ-registration API |
| S13 | `drivers/nvme/host/nvme.c` | NVMe core plus PCIe transport | `drivers/nvme/host/core.c`, `pci.c` | Single transport today |
| S14 | `kernel/locking/spinlock.c`, `include/aether/spinlock.h` | Generic lock API with inline x86 `xchg`/`pause`/`pushfq; cli` | `asm/spinlock.h`, `asm/cmpxchg.h`, `asm/irqflags.h` | Needs a second architecture to justify it |
| S15 | `include/aether/sched.h` | Scheduler API plus `SCHED_YIELD()` (`int $0x22`) and `SCHED_YIELD_VECTOR` | the vector and macro → `asm/` | Trivial; can join S8 |
| S16 | `include/aether/mm.h` | Generic `mm`/VMA API plus `mm_switch` (CR3) and `MM_USER_TOP` | `asm/mmu_context.h`, `asm/page_64_types.h` (`TASK_SIZE`) | Arch-internal |
| S17 | `scripts/make-usb.sh`, `scripts/make-disk.sh` | Both fill the ext2 root (users, `/etc/shadow`, `/bin`); `make-usb.sh` also builds GPT, ESP, and FAT | `scripts/mkrootfs.sh` (shared) + `arch/x86/boot/mkusb.sh` | Tooling only. Validate with `make disk usb` and image boot |
| S18 | `net/core/nic.c`, `net/core/net.c` | NIC registry and probe of e1000; bring-up, DHCP, poll | `net/core/dev.c`; e1000 registers itself (makes `e1000.h` private) | Needs driver registration |
| S19 | `kernel/fork.c` | `thread_yield` (scheduler) next to creation code | `thread_yield` → `kernel/sched/core.c` | Belongs to the `task_struct` track (§5.11) |

### 4.4 Hazards found while mapping

1. **Flag selection by path.** `$(BUILD_DIR)/%.o: %.c` picks `BOOT_CFLAGS`
   with `$(filter boot/%,$<)`. After M4, `arch/x86/boot/efi/*.c` no longer
   matches. The loader would then be compiled with `-mcmodel=kernel -fno-pic`
   and produce a broken PE. Fix: in M0, introduce
   `BOOT_DIR := boot/x86_64/uefi` and select on `$(filter $(BOOT_DIR)/%,$<)`.
   M4 then changes only the variable.
2. **Explicit object targets.**
   `$(BUILD_DIR)/kernel/arch/x86_64/smp_trampoline_blob.o` and
   `$(BUILD_DIR)/user/{hello,shell}/*_blob.o` are spelled out so they can
   depend on the binary they `incbin`. If a target path is missed, the
   generic rule silently takes over and the dependency is lost, so editing
   the shell no longer re-embeds it. Validate by touching `user/shell/shell.c`
   and confirming that `usr/shell_blob.o` rebuilds.
3. **Basename collisions in `build/`.** Objects are `build/<src>.o`, so
   `x.asm` and `x.c` in one directory collide (§2.4 item 2). The proposed tree
   has no such pair. Check this before each stage (§5.1).
4. **Path strings in comments.** 17 source files contain `\file kernel/…` or
   similar text. They are harmless to the build but stale after a move. Update
   them in the same stage as the move (comment-only edits keep the
   byte-for-byte check valid).
5. **Living and historical docs.** 10 documents under `docs/` cite
   `kernel/…` paths. Update the living documents (`build.md`,
   `build-and-run.md`, `comment-style.md`, `fs.md`, `procs.md`, the plans) in
   the stage that changes the path. Leave the dated audits as historical
   records (decision D18).
6. **Editor configuration.** `.vscode/settings.json` currently has
   uncommitted local edits. Update its `includePath` with a targeted edit, not
   by overwriting the file.

---

## 5. Staged migration and validation

### 5.1 Validation applied to every stage

- **Baseline.** Before M1, and again before any stage that follows unrelated
  commits:

  ```sh
  make clean && make all disk
  objcopy --strip-all build/kernel/kernel.elf   base/kernel.stripped
  objcopy --strip-all build/boot/bootloader.so  base/bootloader.stripped
  cp build/BOOTX64.EFI build/*.elf build/bin/*.elf base/
  ```

  Record the `ktest: N run, 0 failed` line and the list of `ktest: [suite]`
  headers from `build/qemu-boot.log`.
- **Pure-move check (M1–M7).** Rebuild with `make clean && make all disk`
  and compare the stripped `kernel.elf` and `bootloader.so` with `cmp`. They
  must be identical.
  - This works because no source uses `__FILE__`, nothing is built with `-g`,
    and the kernel is linked with no build ID. Stripping removes the `STT_FILE`
    symbols that contain source paths.
  - `KERNEL_C_SRCS` order must be kept; reorder in a separate commit if ever
    needed.
  - User ELFs must be identical too. For M8 they must still be identical,
    because the uapi values are unchanged.
  - If `cmp` fails, the stage changed code. Fix the stage rather than accept a
    new baseline.
- **Build hygiene.**
  - `make clean` before each check. Stale `.d` files and objects at old paths
    otherwise hide missing rules.
  - Every warning stays fatal (`-Werror`).
  - No object basename collisions:
    `make -pn | grep -E '^build/.*\.o:'` shows no duplicates.
- **Boot and userland.**
  - `make test` (AHCI root)
  - `BOOT_TEST_USB=1 make boot-test` (xHCI, BOT, SCSI root; USB HID)
  - `BOOT_TEST_NVME=1 make boot-test`
  - `make userland-test` (login, `/bin` programs over serial)
  - Every suite in the baseline list still runs, in the same order, with
    0 failures. The assertion count varies by a few between runs of the
    same binary (some suites loop on timing), so compare it only
    loosely, for example within 1% of the baseline.
- **Images.** `make iso disk usb` succeed, and `build/usb.img` still contains
  `EFI/BOOT/BOOTX64.EFI` and `EFI/OS/KERNEL.ELF` (`mdir -i …`).

### 5.2 M0: preparation (no moves)

- Makefile only. Add `BOOT_DIR` and use it in the flag filter, in
  `BOOT_C_SRCS`, and in `BOOT_LDFLAGS`. Optionally add
  `ARCH_DIR := kernel/arch/x86_64`.
- **Check:** byte-for-byte check plus `make test`.

### 5.3 M1: hoist the generic subsystems

- `git mv kernel/{init,mm,fs,block,drivers,net,lib} .` and
  `git mv kernel/gui gui`.
- `KERNEL_CFLAGS`: `-Ikernel` becomes `-I. -Ikernel`. Update the source
  lists, the `format` list, README, `docs/build.md`, and `.vscode`.
- No `#include` line changes. There are no name clashes: the root has no
  `sched/`, `task/`, `core/`, `syscall/`, `test/`, or `arch/`, and `kernel/`
  no longer has `fs/` and the like.
- **Check:** §5.1 in full. Also confirm that `kernel/` now holds only `arch/`,
  `core/`, `sched/`, `task/`, `syscall/`, `test/`, and `linker.ld`.

### 5.4 M2: Linux subpaths and one-to-one basenames inside subsystems

Three commits, each building and booting on its own.

- **M2a, drivers.** Moves as in §4.2.
  - Update includes only for the headers that moved (`xhci.h`, `usb_hid.h`,
    `ps2kbd.h`, `e1000.h`, `nvme.h`, `serial.h`, `fb.h`).
  - **Check:** the boot-test matrix in full, because every storage path runs
    in it:
    - AHCI, USB, and NVMe roots.
    - `usb-hid: keyboard ready` (USB run).
    - `net: NIC initialised` and a DHCP lease in the serial log (e1000 is
      attached in all QEMU scripts).
    - Framebuffer: a manual `make run-qemu` look at the desktop, because no
      automated test covers it.
- **M2b, `fs`, `block`, `mm`.**
  - `exec.c`→`binfmt_elf.c`, `pagecache`→`mm/filemap.c`,
    `gpt.c`→`partitions/efi.c`, `buddy.c`→`page_alloc.c`,
    `pmm_internal.h`→`internal.h`, `dma.c`→`kernel/dma/direct.c`.
  - **Check:** byte-for-byte; the `pmm`, `buddy`, `mm`, `cache`, `dcache`,
    `vfs`, `gpt`, `ramblk`, and `ext2oracle` suites in the ktest log;
    `make userland-test` (exec path).
- **M2c, `net`.** `socket.c`→`net/socket.c`, `eth.c`→`net/ethernet/eth.c`.
  - **Check:** byte-for-byte; DHCP lease; `make userland-test`; a manual
    `wget` from `make run-qemu` with QEMU user networking.

### 5.5 M3: `arch/x86`

- Move `kernel/arch/x86_64/*`, `mm/vmm.c`, `mm/uaccess.c`, and
  `kernel/linker.ld` as in §4.2. The headers go straight to
  `arch/x86/include/asm/` with `<asm/…>` includes (about 103 lines, done by a
  script).
- Add `-Iarch/x86/include`. Update the trampoline rules and `-T`.
- **Check:**
  - Byte-for-byte; the readelf program headers of `kernel.elf` match the
    baseline.
  - The serial log shows `smp: AP online` for the second CPU (`-smp 2` in
    every QEMU script), `kernel: lapic and timer online`, and
    `kernel: ioapic online`.
  - The `vmm`, `mm`, `sched`, and `userspace` suites pass (TLB shootdown,
    exception-table fixups, ring-3 entry).
  - A `make gdb-qemu` sanity check: break on `kernel_main` with symbols from
    `build/kernel/kernel.elf`.

### 5.6 M4: loader and tooling

- Move `boot/x86_64/uefi`→`arch/x86/boot/efi` (`BOOT_DIR` changes; the
  linker script is renamed). Move `mkiso.sh`, the blobs to `usr/`, and the
  host tools as in §4.2.
- **Check:**
  - Stripped `bootloader.so` is identical. Compare `BOOTX64.EFI` too; if it
    differs only in the PE timestamp, the stripped `.so` comparison is the
    authority.
  - `make iso usb`, then boot from the ISO (`make test`) and from
    `build/usb.img`.
  - `make mkpasswd stdio-selftest` (both self-tests run).
  - Touch `user/shell/shell.c`, rerun `make`, and confirm that
    `build/usr/shell_blob.o` and `kernel.elf` rebuild (§4.4 item 2).

### 5.7 M5: core kernel

- `kernel/core/*`, `kernel/task/*.c`, `kernel/syscall/syscall.c`, and
  `kernel/test/ktrace.*` as in §4.2.
- `syscall.h` becomes `asm/syscall.h`. `ktrace.h` becomes
  `include/aether/ktrace.h`. Switch the `core/`, `task/`, and `sched/` include
  lines to their final M7 form now, so they are rewritten only once.
- **Check:** byte-for-byte. In the ktest log, the `proc`, `sched`, `cred`,
  and `userspace` suites (reap parity, orphan reparenting, WNOHANG, kill
  deferral). `make userland-test` covers `login`, `sudo`, `kill`, and `ps`.

### 5.8 M6: tests

- `kernel/test/` → `lib/ktest/` and per-subsystem `tests/` directories as in
  §4.2. Keep the suites in the same link order and in the same
  `ktest_run_all` order.
- `ktest.h` and `tests.h` move to `include/aether/ktest/`.
- **Check:** byte-for-byte; the same suites run in the same order;
  `kernel/test/` is
  gone.

### 5.9 M7: header placement

- Script the moves in §3.6 and rewrite every remaining quoted cross-directory
  include to `<aether/…>`, `<asm/…>`, or a private `"x.h"`. Rename the guards
  (§3.2).
- Retire `include/os/` and `include/util/`. Only the moves happen here: the
  `bootinfo.h` split (§3.4) is S5, but the file moves as a whole to
  `asm/bootinfo.h`. `socket.h` moves to `include/uapi/aether/socket.h`; the
  kernel includes it through H8 (`<uapi/aether/socket.h>` until M8 adds
  `in.h`).
- Set the final include paths (§3.3), removing `-I.` and `-Ikernel`.
- **Check:**
  - Byte-for-byte.
  - `grep -rE '#\s*include\s*"[^"]*/' arch block drivers fs gui init kernel
    lib mm net usr` returns nothing.
  - Header self-containment: compile each `include/**/*.h` alone
    (`echo '#include <aether/x.h>' | $(CC) $(KERNEL_CFLAGS) -fsyntax-only -x
    c -`).
  - Compile the H6 headers with `BOOT_CFLAGS`.

### 5.10 M8: ABI headers

- Create `include/uapi/aether/{errno,fcntl,in,mman,reboot,socket,stat,wait}.h`
  and `arch/x86/include/uapi/asm/unistd.h` with exactly today's values.
- Kernel: `fs.h` wraps `errno` and `fcntl` (H8); `sys.c` uses `__NR_*` and the
  uapi `stat` struct.
- tinylibc: its headers include the uapi headers and drop their duplicates;
  `syscall.c` uses `__NR_*`. Add the `USER_CFLAGS` and `stdio-selftest`
  include paths.
- This is the first stage that edits code content, so it is a separate commit
  from any move.
- **Check:**
  - User ELFs and stripped `kernel.elf` are identical (same values,
    different spelling), or any difference is shown to be only in symbol
    tables.
  - `_Static_assert`s on the struct sizes.
  - `make userland-test`; `make stdio-selftest mkpasswd`.

### 5.11 Relationship to the `task_struct` refactor

**State.** `docs/task-struct-design.md` Stages 0–3 have landed (commits
`13969cd`, `5230794`, `bff15e1`, `940935c`). The remaining planned work:

- Stage 4, which is optional: `tasks`/`children`/`sibling` lists, `CLONE_*`
  surface, `struct pid`, generic wait queues.
- Renaming the transitional API (`thread_create*`, `process_*`) to `task_*`
  and Linux names.
- The open questions in §7 of that document.

That document recommended a flat `kernel/task/`. This proposal supersedes
that *location*: Linux has no `kernel/task/`; `fork.c`, `exit.c`, and `pid.c`
sit directly in `kernel/` (decision D1). The *content* split it made
(fork/exit/pid) is kept unchanged.

**Separation rules:**

1. No migration stage changes a struct, a function signature, a symbol name,
   or a lock. The byte-for-byte check enforces this mechanically.
2. `task_struct` commits do not move files. If one needs a new file, it
   creates the file directly at its post-migration location.
3. M5–M7 rewrite the same include lines that `task_struct` work touches. So
   either land the pending `task_struct` work before M5, or hold it until M7
   is merged. Do not interleave the two (decision D16).

**Where task code lives after the migration and after the later `task_struct`
work:**

| Concern | After the migration (M5/M7) | After the `task_struct` follow-ups | Linux v6.12 |
|---|---|---|---|
| `struct task_struct`, task states, `TASK_F_*` | `include/aether/sched/task.h` (the moved `task.h`) | the struct and `current` accessors in `include/aether/sched.h`; creation and lifetime API stays in `include/aether/sched/task.h` | `include/linux/sched.h`, `include/linux/sched/task.h` |
| Task creation: `task_clone`, fork, spawn, `process_create_*` | `kernel/fork.c` | `kernel/fork.c` (`task_clone` ≈ `kernel_clone`/`copy_process`; spawn on `task_clone` + exec, per open question 5); `sys_fork`/`sys_spawn` bodies move here from `kernel/sys.c` (S1) | `kernel/fork.c` |
| Kernel threads: `thread_create` | `kernel/fork.c` | `kernel/kthread.c` (`task_create_kernel`); idle tasks via a `fork_idle` counterpart in `kernel/fork.c` | `kernel/kthread.c`, `fork_idle` in `kernel/fork.c` |
| Arch frame setup (`copy_thread`), `struct user_ctx` | `arch/x86/kernel/process.c`, `asm/process.h` | `process.c`; `user_ctx` → `asm/ptrace.h` | `arch/x86/kernel/process.c`, `asm/ptrace.h` |
| `ret_from_fork`, context switch | `arch/x86/entry/entry_64_switch.asm` | unchanged | `arch/x86/entry/entry_64.S` |
| `execve` | ELF loading in `fs/binfmt_elf.c`; the `sys_execve` body in `kernel/sys.c` | `fs/exec.c` (`task_execve`) | `fs/exec.c`, `fs/binfmt_elf.c` |
| Exit, wait, reap, orphan reparenting: `task_exit`, `process_wait_timeout`, `process_reap*` | `kernel/exit.c` | `kernel/exit.c` (`do_exit`, `do_wait` counterparts); `sys_exit` and `sys_waitpid` bodies move here | `kernel/exit.c` |
| Kill and deferred kill | `process_kill` in `kernel/exit.c`; `sched_kill` in `kernel/sched/core.c` | `kernel/signal.c` once signals exist (`signal_struct`, Stage 4+) | `kernel/signal.c` |
| PID table, `find_ref`/`put`, `process_ps` | `kernel/pid.c` | `kernel/pid.c` plus `include/aether/pid.h` (`struct pid` when PGID or SID arrive); `ps` text output → `fs/proc/` if a procfs arrives | `kernel/pid.c`, `include/linux/pid.h` |
| Scheduling: run queue, `schedule`, wake, sleep list, reaper, lazy-TLB mm switch | `kernel/sched/core.c`, public `include/aether/sched.h` | `core.c`; private run-queue state in `kernel/sched/sched.h`; `thread_yield` → `core.c` (S19); idle loop C side → `kernel/sched/idle.c`; generic wait queues → `kernel/sched/wait.c` + `include/aether/wait.h`; `sched_sleep_ms` → `kernel/time/` | `kernel/sched/{core,idle,wait}.c`, `kernel/sched/sched.h`, `include/linux/wait.h`, `schedule_timeout` in `kernel/time/timer.c` |
| Credentials | `kernel/cred.c`, `include/aether/cred.h` | unchanged (embedded cred, Departure 1 of that document) | `kernel/cred.c` |
| `files_struct`, `fs_struct` | `fs/file.c` + `include/aether/fdtable.h`, `fs/fs_struct.c` + `include/aether/fs_struct.h` | unchanged | `fs/file.c`, `include/linux/fdtable.h`, `fs/fs_struct.c`, `include/linux/fs_struct.h` |

---

## 6. Decisions that need maintainer input

| # | Decision | Recommendation | Alternatives and their cost |
|---|---|---|---|
| D1 | Flatten `kernel/` into Linux's top-level directories (supersedes the `kernel/task/` location in `task-struct-design.md`) | Flatten | Keep a `kernel/` umbrella with Linux-named subdirectories: less churn, but every path keeps an extra level that Linux does not have |
| D2 | Arch directory name | `arch/x86` with `_64` file suffixes | `arch/x86_64`: matches today's naming, but differs from Linux |
| D3 | Ownership of `vmm.c`/`vmm.h` | `arch/x86/mm/`, `asm/vmm.h` | Keep it in `mm/`: drivers keep including an "mm" header that is really x86 page tables |
| D4 | Placement and naming of the boot handoff | `asm/bootinfo.h`; keep the `os_`/`OS_` names during the move; rename to `aether_` in a separate cosmetic commit (or never) | `include/aether/bootinfo.h`, if the maintainers want an arch-neutral protocol shape |
| D5 | Loader location and name | `arch/x86/boot/efi/` | `arch/x86/boot/uefi/` (keeps the current spelling); `drivers/firmware/efi/loader/` + `arch/x86/boot/efi/paging.c` (only worthwhile with a second architecture) |
| D6 | Page-cache owner | `mm/filemap.c` | Keep it in `fs/` (`fs/pagecache.c`): closer to today's mental model, but differs from Linux |
| D7 | GUI location | top-level `gui/`; font in `lib/fonts/` | `drivers/video/gui/` or `drivers/gpu/`: wrong ownership (the GUI consumes drivers, it is not one) |
| D8 | Test layout and namespace | per-subsystem `tests/*_ktest.c`, `lib/ktest/`, `include/aether/ktest/` | One `lib/ktest/tests/` directory: simpler Makefile, but test-only includes keep subsystem headers public. `include/ktest/` would mirror `include/kunit/` |
| D9 | Basename policy | Rename only one-to-one matches (§2.4 item 4) | Keep every basename (minimal), or rename aggressively (misleading for mixed files) |
| D10 | `docs/` vs `Documentation/` | Keep `docs/` | Renaming means updating the README, cross-doc links, and the release workflow's `paths-ignore` |
| D11 | Embedded user images | `usr/` | `init/` (single user today), or keep them in `user/` |
| D12 | Syscall numbering | Hand-written `asm/unistd.h` in M8; a `syscall_64.tbl` plus generator together with S1. Document the private 500–599 and 600–699 ranges | Move the private calls to numbers above Linux's range, or retire them (`spawn` on `fork`+`exec`, `listdir` → `getdents64`) |
| D13 | Kernel linker script | Keep a static `vmlinux.lds` during the migration | Preprocess `vmlinux.lds.S` with cpp so `KERNEL_VMA`/`LMA` come from `asm/page_64_types.h` (removes the duplicate) |
| D14 | Include syntax | `<aether/…>` and `<asm/…>`; private headers quoted (§3.2) | Quoted `"aether/…"` throughout: works, but differs from Linux and loses the visual public/private split |
| D15 | DHCP and DNS in the kernel | Keep (`SYS_DNS` is ABI) | Move DNS into tinylibc over UDP sockets and retire `SYS_DNS` (an ABI change) |
| D16 | Ordering with the `task_struct` follow-ups | Land the pending `task_struct` work before M5, or freeze it during M5–M7 | Interleaving makes rebases painful and defeats the byte-for-byte check |
| D17 | QEMU test harness location | Keep `scripts/test-*-qemu.sh` | `tools/testing/qemu/` (Linux's `tools/testing/ktest/` is the counterpart, but "ktest" already means something else in AetherOS) |
| D18 | Historical docs | Update living docs; leave the dated audits untouched | Annotate the audits with a path-translation note |
| D19 | Build system shape | Keep one explicit Makefile during the migration | After M8, per-directory `obj-y` fragments included by the top-level Makefile, closer to Kbuild |
| D20 | Logging header | `include/aether/serial.h` as is | Add an `include/aether/printk.h` facade so 44 call sites stop depending on a UART driver |
| D21 | Driver initialization | Explicit calls in `init/main.c` (today) | An initcall table (a `.initcall` section in `vmlinux.lds`), which would make `ahci.h`, `nvme.h`, `usb/*.h`, and `ext2_fs.h` private |

---

## 7. Risks

- **Silent flag change for the loader** (§4.4 item 1). This is the most
  dangerous mechanical mistake, and M0 removes it before any move happens.
- **Lost `incbin` dependencies** (§4.4 item 2). Wrong behaviour would go
  unnoticed until someone edits the shell. The M4 check covers it.
- **Unnoticed behaviour changes during the moves.** The byte-for-byte check
  of stripped binaries rules these out for M1–M7, and M8 must keep every ABI value. Keep the stage commits free
  of anything else.
- **Rebase cost for in-flight work.** Announce each stage and land it
  quickly. Pure `git mv` commits keep `git log --follow` and `git blame -C`
  working.
- **Headers made private too early.** A header that becomes private (H5)
  while a caller in another subsystem still includes it breaks the build in
  M7. That is a loud, easy-to-fix failure. The §3.6 "Users" column is the
  checklist.
