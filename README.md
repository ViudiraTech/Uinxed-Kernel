<div align="center">
  <img src="https://github.com/user-attachments/assets/cb3f4ec8-4504-4fe9-b402-8d1588a986a8" height="200" width="200"/>
  <h1 align="center">Uinxed-Kernel</h1>
  <h3 align="center">A UNIX-like x86-64 kernel written from scratch.</h3>
</div>

<div align="center">
  <img src="https://img.shields.io/badge/License-Apache2.0-blue"/>
  <img src="https://img.shields.io/badge/Language-C-orange"/>
  <img src="https://img.shields.io/badge/Hardware-x64-green"/>
  <img src="https://img.shields.io/badge/Firmware-UEFI/Legacy-yellow"/>
  <a href="https://deepwiki.com/ViudiraTech/Uinxed-Kernel"><img src="https://deepwiki.com/badge.svg" alt="Ask DeepWiki"></a>
</div>

<div align="center">

  **English (current)** | [中文](docs/README_zh.md) | [日本語](docs/README_ja.md) | [한국어](docs/README_ko.md) | [Русский](docs/README_ru.md) | [Français](docs/README_fr.md)

</div>

---

## Overview

Uinxed is a monolithic, UNIX-like operating system kernel for x86-64, written from scratch in C. It boots through the [Limine](https://limine-bootloader.org/) bootloader in both UEFI and Legacy mode, brings up all cores via SMP, and implements a Linux-compatible syscall ABI (Linux 6.12 x86-64 numbering, syscalls 0-462).

The project aims to build a practical, self-contained kernel with modern design principles: an EEVDF scheduler, a unified page cache with swap support, a full VFS with multiple filesystems, a Linux-style networking and socket layer, and a growing set of device drivers. Unimplemented syscalls return `-ENOSYS`, keeping the ABI surface predictable as it grows.

> **Current status:** The current development image boots Alpine Linux 3.23 on x86-64 and can bring up the Xfce (X11) desktop with a working terminal. The PS/2 keyboard/mouse path, evdev consumers, poll/epoll wakeups, and the EEVDF scheduler are under active validation. This remains an experimental kernel; GPU, VirtIO, audio, and parts of the Linux-compatible ABI may still be incomplete. Runs on physical servers including Dell PowerEdge R410. It can also run OpenJDK 17 for Java applications, play Minecraft, and host a Minecraft server smoothly at full TPS.

## Core Features

### Scheduling & Process Management

- EEVDF (Earliest Eligible Virtual Deadline First) scheduler with per-CPU runqueues and a red-black tree timeline (`vruntime`, `deadline`, `vlag`, `weight`)
- SMP-aware task placement, CPU migration, load balancing, and IPI-based preemption
- Two-phase wait queues that avoid lost wakeups, plus timed waits backed by the scheduler timer queue
- Priority Inheritance (PI) for robust mutex and futex semantics
- Kernel threads and user processes with per-process VMAs, file descriptor tables, and credentials
- Linux-compatible `ptrace` and cgroups with a pids controller

### Memory Management

- Physical frame allocator (binary buddy) and standard 4-level paging with 4 KiB, 2 MiB, and 1 GiB pages
- Higher-half direct map (`HHDM`) and a buddy-backed kernel heap/slab allocator
- Unified page cache with page locking, LRU reclaim, dirty-page writeback, readahead, and truncation
- Swap subsystem for anonymous memory: multiple swap areas, slot allocation, and swap-in/swap-out fault handling

### VFS & Filesystems

- UNIX-style virtual filesystem with mount points, inode-like nodes, and a callback-based driver interface
- Root filesystem from an initramfs (newc CPIO, optionally gzip-compressed) unpacked into tmpfs, or from a block device selected by `root=`; procfs, sysfs, devtmpfs, and cgroupfs for virtual views
- FAT12/16/32/exFAT (via FatFS with 64-bit LBA and variable sector sizes), ext2/ext3/ext4, NTFS, and ISO 9660 (with Rock Ridge)

### Networking

- In-house protocol stack: Ethernet, ARP, IPv4/IPv6, ICMP/ICMPv6, NDP, UDP, and TCP
- Ethernet NIC drivers: Intel e1000/e1000e (82540EM, 82545EM, 82546EB, 82541PI, 82574L) and Realtek RTL8139/RTL8169, behind a generic network-device abstraction
- Linux `AF_INET` / `AF_INET6` socket ABI (`SOCK_DGRAM` / `SOCK_STREAM`), a DHCP client, and `/proc/net` / `/sys/class/net` views

### ABI & IPC

- Linux x86-64 syscall ABI (Linux 6.12 numbering, 0-462)
- `AF_UNIX`, `AF_NETLINK`, `AF_INET`, `AF_INET6` sockets
- pipes, `epoll`, `eventfd`, `timerfd`, `signalfd`, `memfd`, `pidfd`, POSIX message queues, and System V IPC
- futexes with Priority Inheritance plus the futex2 syscalls (`futex_wait` / `futex_wake` / `futex_requeue` / `futex_waitv`); `mmap` / `munmap` / `mremap` backed by the page cache
- inotify for filesystem event notification
- POSIX termios and Linux TTY ioctls, including Unix98 PTYs and multiple virtual terminals (VTs, default 8)
- Loadable kernel modules via `init_module` / `finit_module` / `delete_module`

### Security & Tracing

- seccomp filters with `no_new_privs`, user notifications, and seccomp event support
- Linux-compatible `ptrace` inspection, process lifecycle events, and syscall-stop handling

### Drivers

- **Input:** PS/2 keyboard and mouse, Linux-compatible `evdev`, USB HID (keyboard, mouse, consumer control)
- **Storage:** IDE/ATA, AHCI (SATA), NVMe, PC floppy controller (ISA DMA), and USB Mass Storage (Bulk-Only Transport / SCSI)
- **Audio:** Sound Blaster 16, Intel HD Audio, VirtIO sound (virtio-snd), and an ALSA-compatible PCM/control ABI
- **Display:** DRM/KMS core with a generic GPU driver registry (VirtIO-GPU and Bochs dispi drivers, with simpledrm as the default software fallback), GOP framebuffer console with bitmap fonts
- **Bus:** PCI/PCIe (ECAM + legacy), USB host controllers (UHCI/OHCI/EHCI/xHCI), and I2C
- **Platform:** ACPI, HPET, RTC, serial, IEEE 1284 parallel port, TPM (TIS/CRB, TPM 1.2/2.0), and Intel/AMD CPU microcode loading

## Architecture

The kernel boots through Limine, which hands off to `kernel_entry()` in `init/main.c`. Early init brings up SIMD state, serial output, the physical allocator, paging, and the heap; the platform layer then probes ACPI, TPM, TSC, and SMP. Process management, signals, syscalls, the VFS, filesystems, IPC, the device model, and drivers are initialized next. `mount_root_filesystem()` in `init/do_mounts.c` then mounts the root filesystem from an initramfs module or the `root=` kernel parameter. `swapper_run_init()` in `init/do_init.c` then creates PID 1 from the first working candidate among `init=`, `CONFIG_INIT_PATH`, `/sbin/init`, `/etc/init`, `/bin/init`, `/bin/sh`, and (when `CONFIG_INIT_MODULE` is enabled) the bootloader-provided `init` module, which is loaded directly from the Limine module data and does not replace the root filesystem. After kernel workers are started, init becomes runnable and `sched_start()` begins scheduling.

```
Limine (UEFI/Legacy)
               |
               v
+------------------------------+     +-------------------------------+
| Early init                   |---->| Platform & drivers            |
| FPU/SSE -> serial -> alloc   |     | ACPI -> SMP -> PCI -> storage |
| paging -> heap -> modules    |     | net -> audio -> input -> USB  |
+------------------------------+     +-------------------------------+
               |                                    |
               v                                    v
+------------------------------+     +-------------------------------+
| VFS & filesystems            |     | Kernel services               |
| tmpfs/procfs/sysfs -> FAT    |     | scheduler -> processes -> IPC |
| ext/NTFS/ISO9660             |     | syscalls -> signals -> cgroups|
+------------------------------+     +-------------------------------+
               |                                    |
               +-----------------+------------------+
                                 |
                                 v
                   sched_start() -> init (PID 1)
```

## Getting Started

### Prerequisites

- **make**, **gcc** (13.3+ recommended), **qemu**, **xorriso**
- **clang-format**, **clang-tidy** (formatting and static analysis)
- **kconfig-frontends** + **libncurses-dev** (for `menuconfig`)

Debian/Ubuntu:

```bash
sudo apt update
sudo apt install make gcc qemu-system xorriso clang-format clang-tidy kconfig-frontends libncurses-dev dos2unix
```

ArchLinux:

```bash
pacman -Sy make gcc qemu-system xorriso clang-format clang-tidy kconfig-frontends libncurses-dev dos2unix
```

### Build

```bash
git clone https://github.com/ViudiraTech/Uinxed-Kernel.git
cd Uinxed-Kernel
make
```

This produces `UxImage` (the kernel image) and `Uinxed-x64.iso` (a bootable CD image).

### Run in QEMU

```bash
make run
```

`make run` boots the ISO with `-machine q35`, OVMF firmware, and `-serial stdio`, so serial output appears in your terminal.

### Run on physical hardware

**UEFI mode**

1. Convert the target drive to a GPT partition table and create an ESP.
2. Copy the contents of `./assets/Limine` to the ESP.
3. Copy `UxImage` to `EFI/Boot/` on the ESP.
4. Boot in 64-bit UEFI mode (Secure Boot disabled).

**Legacy mode**

1. Burn `Uinxed-x64.iso` to a drive.
2. Boot from it on a 64-bit machine.

Both modes also work via [Ventoy](https://www.ventoy.net/): copy the ISO onto the drive and select it from the boot menu.

## Project Layout

```
Uinxed-Kernel/
|-- assets/           # Build and boot resources
|-- boot/             # Boot protocol structures and interfaces
|-- docs/             # Project documentation and technical notes
|-- drivers/          # Hardware drivers and device support
|-- fs/               # File system implementations and VFS components
|-- include/          # Kernel headers and public interfaces
|-- init/             # Kernel entry and initialization routines
|-- ipc/              # Inter-process communication mechanisms
|-- kernel/           # Core kernel subsystems and runtime services
|-- libs/             # Internal kernel libraries and utility functions
|-- mem/              # Memory management subsystem
|-- net/              # Network stack and protocol implementations
|-- scripts/          # Build, configuration, and maintenance scripts
|-- security/         # Security and policy-related components
|-- tools/            # Development, debugging, and auxiliary tools
|-- .clang-format     # Code formatting configuration
|-- .clang-tidy       # Static analysis configuration
|-- .config-default   # Default kernel configuration
|-- .gitignore        # Git ignore rules
|-- CONTRIBUTING.md   # Contribution guidelines
|-- CREDITS           # Contributors
|-- Kconfig           # Kernel configuration system
|-- LICENSE           # Project license (Apache License 2.0)
|-- Makefile          # Build system
|-- NOTICE            # Third-party licenses and attribution notices
|-- README.md         # Project overview and introduction
`-- SECURITY.md       # Security policy and vulnerability reporting
```

## FAQ

**What development commands are available?**

Run `make help` to list all supported targets (format, check, menuconfig, gen.clangd, etc.).

**"XXX.h file not found" errors in my editor?**

If you use clangd as your LSP server, generate a project config with:

```bash
make gen.clangd
```

For other LSP servers, adapt your configuration from the Makefile.

**How do I read the kernel log?**

Log output is sent to the boot console. By default it goes to the screen (`tty0`, set via `kernel_cmdline: console=tty0` in `assets/Limine/Limine/limine.conf`). To capture logs over a serial port:

1. Change `kernel_cmdline` in `limine.conf` to `console=ttyS0` (or `ttyS1`-`ttyS3`).
2. Rebuild and run. `make run` already attaches QEMU's serial output to your terminal (`-serial stdio`).

The `console=` parameter accepts `tty0` (VGA screen) and `ttyS0`-`ttyS3` (serial ports). Note that the screen console buffers output and may drop data if the VGA queue overflows or the kernel hangs mid-boot; a serial console is the reliable way to debug hangs. `plogk` debug messages are compiled in only when `CONFIG_KERNEL_LOG` is enabled.

**How does the kernel choose the root filesystem and init?**

Before PID 1 starts, `mount_root_filesystem()` mounts the root filesystem: an `initramfs` Limine module (newc CPIO, optionally gzip-compressed) is unpacked into a tmpfs root; otherwise `root=` selects a block device by `/dev/...`, `major:minor`, hexadecimal device number, `PARTUUID=` (with optional `/PARTNROFF=`), or `PARTLABEL=`, and the registered filesystems are probed. A failure panics with `VFS: Unable to mount root fs on ...`.

`swapper_run_init()` then tries `init=`, `CONFIG_INIT_PATH`, `/sbin/init`, `/etc/init`, `/bin/init`, `/bin/sh`, and finally a bootloader `init` module when `CONFIG_INIT_MODULE` is enabled, panicking with `No working init found.` if none works. The `init` module is loaded directly from Limine module data, not from the root filesystem, and does not replace it.

**Are all Linux syscalls implemented?**

No. The syscall table follows Linux 6.12 x86-64 numbering (syscalls 0-462), but only a subset is implemented. Unimplemented syscalls return `-ENOSYS` instead of crashing, and the set grows as the project develops.

**Why isn't a driver I expected working (e.g. VirtIO-GPU, SB16)?**

Some subsystems are disabled by default in Kconfig. For example, `VIRTIO`, `VIRTIO_GPU`, `BOCHS`, `AUDIO_SB16`, `AUDIO_VIRTIO_SND`, and `FLOPPY` default to `n`. Enable them with `make menuconfig` (requires kconfig-frontends and libncurses-dev), then make sure the corresponding device is present in your VM or on your hardware. GPU drivers are discovered through the registry in `drivers/gpu/gpu_drivers.c`; adding a new GPU driver means one entry there. The build reads `.config` if present, otherwise `.config-default`; the generated `.config` takes precedence.

**Can I run this on real hardware?**

Yes, but treat it as an experimental kernel. Follow the physical-hardware steps above, and prefer disposable machines or test disks - filesystem drivers are not yet safe for important data.

## License & Disclaimer

### License

This project is licensed under the [Apache License 2.0](LICENSE).
This distribution includes third-party software, each under its own license. Full attribution and license texts are collected in [NOTICE](NOTICE).
Parts of the codebase reference and reimplement Linux kernel interfaces for interoperability. These are independent implementations of public interfaces and specifications; they do not contain Linux kernel source code.

### Disclaimer

Uinxed is an experimental kernel under active development. It is provided "as is", without warranty of any kind, express or implied, including but not limited to the warranties of merchantability or fitness for a particular purpose.

- The kernel and its filesystem drivers are **not** safe for production data. Use only with disposable disks or virtual machines.
- Hardware support is incomplete; running on untested real hardware may cause hangs, crashes, or data loss.
- The project is not affiliated with Linux, Limine, or any referenced open-source project. All trademarks belong to their respective owners.

By using this software you acknowledge that you do so at your own risk.

## Contact

- Email: rainy101112@163.com | 2609948707@qq.com | 3585302907@qq.com
- Discord: [Join the server](https://discord.gg/nTkg7HCpy7)
- QQ Group: [983673299](https://qm.qq.com/q/8goacFf1iU)
