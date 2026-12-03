# Building and running AetherOS

These instructions target Ubuntu 24.04 on x86-64. AetherOS runs as a guest
operating system in QEMU.

## Install dependencies

Run these commands in your terminal; `sudo` may ask for your password:

```sh
sudo apt-get update
sudo apt-get install -y build-essential nasm xorriso mtools dosfstools parted e2fsprogs qemu-system-x86 ovmf
```

## Build and test

From the project directory:

```sh
cd /home/gc/AetherOS
./scripts/check-deps.sh
make -j"$(nproc)"
make disk iso
make test
```

The build produces:

- `build/esp/`: EFI bootloader and kernel, used by the interactive QEMU launcher.
- `build/disk.img`: writable ext2 data disk containing user programs and accounts.
- `build/os.iso`: bootable ISO used by the boot smoke test.

`make test` boots QEMU, checks kernel initialization and self-test results, then
stops the guest. Its serial log is saved in `build/qemu-boot.log`.
For an additional test that logs in and exercises user programs, run
`make userland-test`.

The boot test defaults to 512 MiB of guest RAM. To exercise both DMA32 and
NORMAL allocator zones (including memory above 4 GiB):

```sh
BOOT_TEST_MEMORY=5G BOOT_TEST_TIMEOUT=120s \
  BOOT_TEST_LOG=build/qemu-buddy-5g.log make test
```

For the USB/xHCI data-disk path, add `BOOT_TEST_USB=1`. Run these tests
sequentially: they use the same writable `build/disk.img`.

## Run interactively

```sh
make run-qemu
```

The launcher builds any required boot and data-disk files, then starts QEMU
with a serial console in the current terminal and no graphical display.
Log in using:

```text
Username: root
Password: root
```

Try these commands after logging in:

```sh
whoami
id
ls /bin
ps
free
```

To exit QEMU, press **Ctrl+A**, release the keys, then press **X**.

## OVMF firmware detection

If a run or test reports `OVMF firmware not found`, set `OVMF_CODE` to the
installed firmware file. On Ubuntu installations that provide the 4 MiB image:

```sh
export OVMF_CODE=/usr/share/OVMF/OVMF_CODE_4M.fd
make test
make run-qemu
```

The environment variable applies to both the test scripts and the interactive
launcher. If that file is absent, use the actual installed `OVMF_CODE` firmware
path instead.

## Build attempt status (2026-11-23)

The initial build stopped because `nasm` was missing. Image-building tools,
QEMU, and OVMF firmware were also unavailable. Dependency installation could
not proceed because `sudo` required an interactive password.

The host-side checks completed successfully:

```sh
make mkpasswd stdio-selftest
```

The password-hashing self-test and all stdio self-test checks passed. The full
OS build and QEMU boot tests remain unverified until dependencies are installed
and the commands above complete.
