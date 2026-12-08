# Building AetherOS

Instructions for building AetherOS from source on a Linux x86-64 host.
Every command below was verified on Ubuntu 24.04 (WSL2); the same steps run in
CI on every push (`.github/workflows/ci.yml`).

## Requirements

Build tools (`gcc`, `ld`, `objcopy`, `make`, `nasm`) are required for any
build. The remaining tools are only needed by specific targets — see the
table below.

On Debian/Ubuntu install everything at once:

```sh
sudo apt-get update
sudo apt-get install -y \
    build-essential nasm binutils \
    xorriso mtools dosfstools \
    parted e2fsprogs \
    qemu-system-x86 ovmf
```

Then verify:

```sh
./scripts/check-deps.sh
```

The script fails on a missing build tool and warns about tools missing for
optional targets (images, QEMU tests).

## Quick start

```sh
make -j"$(nproc)"   # build bootloader + kernel → build/esp/
make disk           # build/disk.img — ext2 data disk with user programs
make iso            # build/os.iso — bootable ISO
make test           # boot smoke test in QEMU (non-interactive)
```

## Build targets

| Target | Produces | Tools required beyond the build tools |
|---|---|---|
| `make` / `make all` | `build/esp/` — UEFI bootloader + kernel ELF | — |
| `make disk` | `build/disk.img` (10 MiB, GPT + ext2 with `/bin/*`, `/etc`) | `parted`, `mkfs.ext2`, `debugfs` (e2fsprogs), `dd` |
| `make iso` | `build/os.iso` — bootable El Torito ISO | `xorriso`, mtools (`mformat`, `mmd`, `mcopy`) |
| `make usb` | `build/usb.img` (64 MiB, FAT16 ESP + ext2) | same as `disk` plus `mkfs.fat` (dosfstools), mtools |
| `make flash DISK=/dev/sdX` | writes `usb.img` to a real drive (**destructive**) | `dd` |
| `make run-qemu` | interactive QEMU session | `qemu-system-x86_64`, OVMF firmware |
| `make test` (alias `boot-test`) | boot smoke test; log in `build/qemu-boot.log` | `qemu-system-x86_64`, OVMF, `timeout` (also needs `iso` + `disk`) |
| `make userland-test` | logs in over serial and exercises `/bin` programs | same as `test` |
| `make clean` | removes `build/` | — |

Notes:

- `make all` alone needs nothing but the compiler toolchain — you can build
  the kernel and bootloader on a machine that cannot create images or run
  QEMU.
- Two host-side self-test tools (`build/mkpasswd`, `build/stdio-selftest`)
  are compiled with the host C compiler and run their self-checks as part of
  the `disk`/`usb` builds; a broken hash or `snprintf` implementation fails
  the build rather than producing a broken image.

## Build outputs

```
build/
  BOOTX64.EFI              UEFI bootloader (PE32+ EFI application)
  kernel/kernel.elf        higher-half kernel ELF
  esp/EFI/BOOT/BOOTX64.EFI copy staged for the ESP
  esp/EFI/OS/KERNEL.ELF    copy staged for the ESP
  disk.img                 data disk used by QEMU tests and run-qemu
  os.iso                   bootable ISO used by the smoke tests
  usb.img                  flashable image for real hardware
  qemu-boot.log            serial log from the last boot smoke test
```

## Toolchain and knobs

- `CC`, `LD`, `NASM`, `OBJCOPY`, `HOSTCC` can be overridden through the
  environment (the Makefile uses `?=`).
- Everything compiles `-ffreestanding` with `-Werror`; the kernel uses
  `-mcmodel=kernel -mno-red-zone -mgeneral-regs-only`, user programs link at
  `0x400000` against the bundled tinylibc in `user/libc/`.
- `ROOT_PASSWORD=...` overrides the root password baked into `disk.img` /
  `usb.img` (default `root`).

## Code style

The C style lives in `.clang-format` at the repository root: 4-space
indents, an 80-column wrap, function braces on their own line with
control-flow braces attached, pointers binding right, and the column
alignment the headers already use (`#define` values, declaration names,
assignments, and trailing comments).  It encodes the existing style, so
formatting a conformant file is a no-op:

```sh
clang-format -i fs/vfs.c            # one file, in place
make format                         # every C source and header
```

`make format` is deliberate and not part of any build.  The scheduler,
arch and mm sources (37 files) were written with tabs before the config
existed and converge to it when formatted, and lines past 80 columns
rewrap.  Two things are intentionally *not* enforced: comments are never
reflowed — the 80-column comment wrap and the
`/* ---- section banner ---- */` style are hand-maintained — and include
order is left alone: each file's own header comes first, then
freestanding `<stdint.h>`-style headers, then the rest alphabetical.

## Running and testing

```sh
make run-qemu
```

Boots to a login prompt on the serial console (`-serial stdio`,
`-display none`; add `-display gtk` in `scripts/run-qemu.sh` to see the
framebuffer desktop). Log in as `root` / `root`. Exit with **Ctrl+A, X**.

The scripts auto-detect OVMF in the usual install locations. If they report
`OVMF firmware not found`, point them at your firmware explicitly:

```sh
export OVMF_CODE=/usr/share/OVMF/OVMF_CODE_4M.fd   # Ubuntu 24.04
```

`OVMF_CODE` applies to `make test`, `make boot-test`, `make userland-test`,
and `make run-qemu`. Useful test knobs (see `scripts/test-boot-qemu.sh`):

- `BOOT_TEST_TIMEOUT` — overall budget (default `60s`; QEMU runs under TCG
  when no `/dev/kvm`, which is slower — CI uses `45s` for the AHCI leg and
  `120s` for the USB leg).
- `BOOT_TEST_USB=1` — attach the data disk only over USB/xHCI, forcing the
  root mount through the USB mass-storage stack.
- `BOOT_TEST_MIN_KTESTS` — minimum in-kernel assertions expected (default
  8000; a healthy boot currently runs ~21309).

## Building without root

If you cannot `sudo apt-get install`, the .deb packages can be downloaded
and unpacked into a local prefix (verified on Ubuntu 24.04; package names
with the `t64` suffix are release-specific):

```sh
mkdir -p ~/local-os/pkgs ~/local-os/tree && cd ~/local-os/pkgs
apt-get download \
    nasm mtools parted libparted2t64 dosfstools \
    xorriso libisoburn1t64 libisofs6t64 libburn4t64 \
    ovmf \
    qemu-system-x86 qemu-system-common qemu-system-data seabios ipxe-qemu \
    libfdt1 libpmem1 librdmacm1t64 libndctl6 libdaxctl1 libslirp0 libaio1t64
for d in *.deb; do dpkg -x "$d" ../tree; done
```

If `ldd ../tree/usr/bin/qemu-system-x86_64` still reports `not found`
libraries, `apt-get download` them by name and re-extract.

QEMU needs three more things that a system install provides, so set them up
in the local prefix:

```sh
# ROM/BIOS files: link seabios + iPXE into qemu's data dir
for f in ../tree/usr/share/seabios/* ../tree/usr/lib/ipxe/qemu/*.rom; do
    ln -sf "$(readlink -f "$f")" ../tree/usr/share/qemu/
done

# Wrapper so qemu finds its data dir without -L
mkdir -p ../wrap
printf '#!/bin/sh\nT=$HOME/local-os/tree\nexec "$T/usr/bin/qemu-system-x86_64" -L "$T/usr/share/qemu" "$@"\n' \
    > ../wrap/qemu-system-x86_64
chmod +x ../wrap/qemu-system-x86_64
```

Then export the environment before running `make`:

```sh
export PATH=$HOME/local-os/wrap:$HOME/local-os/tree/usr/sbin:$HOME/local-os/tree/usr/bin:$PATH
export LD_LIBRARY_PATH=$HOME/local-os/tree/usr/lib/x86_64-linux-gnu
export QEMU_MODULE_DIR=$HOME/local-os/tree/usr/lib/x86_64-linux-gnu/qemu
export OVMF_CODE=$HOME/local-os/tree/usr/share/OVMF/OVMF_CODE_4M.fd
```

With these exports, `make all`, `make disk`, `make iso`, `make usb`,
`make test`, `BOOT_TEST_USB=1 make boot-test`, `make userland-test`, and
`make run-qemu` all work exactly as documented above.
