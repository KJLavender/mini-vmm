# mini-vmm

**English** | [繁體中文](README.zh-TW.md)

A small virtual machine monitor (VMM) written in C, directly on top of Linux KVM. A VMM is the program that creates a virtual machine: it sets up the guest's memory and CPUs, pretends to be its hardware, and runs it. QEMU, Firecracker and Cloud Hypervisor are VMMs; this one is about 3,800 lines and built for learning.

It can boot a Linux kernel to a shell, give the guest a virtio disk with several queues, save the whole VM to disk and bring it back in a new process, and keep a live backup copy of a running VM that takes over when the main one is killed.

The real question behind it is narrow: **when you save a virtio device, which parts of its queue state actually need to be saved?** The `docs/` folder has the measurements.

## What works

| Step | What you can try |
|---|---|
| Real mode guest | A few bytes of 16-bit code print `Hello from guest` through an I/O port |
| 64-bit guest | The VMM builds page tables and a GDT itself and starts the guest directly in long mode |
| Boot Linux | Boots a bzImage with an initramfs to a busybox shell on a serial console. ACPI tables (made by the VMM) give the guest several CPUs |
| virtio-blk | A virtio-mmio disk with up to 16 queues. Linux uses one queue per CPU, so 4 vCPUs means 4 queues in use |
| Snapshot / restore | Ctrl-A s saves the VM and exits; `mini-vmm restore` continues it in a new process. Three formats for the queue state (below) |
| Mini Remus | The VM is copied to a backup process every 20–100 ms. Console output is held until the backup has the matching copy. Kill the main VM and the backup carries on |

virtio is the standard way virtual machines talk to virtual disks and network cards. A virtqueue is the ring buffer in guest memory that the guest driver and the device use to pass requests.

## Requirements

- Linux on x86-64 with `/dev/kvm`. Developed and tested on Windows 11 + WSL2 (Ubuntu, kernel 6.18) with nested virtualization on, and an AMD Zen 5 CPU.
- `gcc`, `make`, GNU `as`/`ld`, `python3`, `mkfs.ext4`.
- A statically linked busybox, either at `vendor/busybox` or on your `PATH` (Ubuntu: `apt install busybox-static`). It is not included.
- A guest kernel. By default the Makefile uses the kernel that ships with WSL2 (`/mnt/c/Program Files/WSL/tools/kernel`). On other systems pass `KERNEL=/path/to/bzImage`; it needs `CONFIG_ACPI`, `CONFIG_VIRTIO_MMIO`, `CONFIG_VIRTIO_BLK`, `CONFIG_SERIAL_8250` and `CONFIG_BLK_DEV_INITRD`.

## Build and run

```bash
make                    # builds build/mini-vmm and the two small test guests
make run-m1             # real mode: prints "Hello from guest"
make run-m2             # long mode: prints "Hello from 64-bit long mode"
make run-linux VCPUS=4  # boots Linux with a 64 MiB ext4 disk as /dev/vda
```

In the Linux console:

| Keys | What happens |
|---|---|
| Ctrl-A s | Save a snapshot to `SNAPDIR` (default `/tmp/mini-vmm-snap`) and exit |
| Ctrl-A c | Save a snapshot and keep running |
| Ctrl-A d | Print the state of every virtqueue |
| Ctrl-A x | Quit |

Inside the guest, `mount -t ext4 /dev/vda /mnt` gives you the disk, and `reboot -f` exits the VM.

```bash
make run-restore        # continue the saved VM in a new process
```

Choose the queue state format with `FORMAT=v0|v1|v2` on both commands. All options are listed by `build/mini-vmm` with no arguments.

### Mini Remus

```bash
build/mini-vmm backup /tmp/remus.sock /tmp/remus-dir &
build/mini-vmm linux -k "$KERNEL" -i build/initramfs.cpio.gz -m 256 -R /tmp/remus.sock -I 50
# kill -9 the primary; the backup prints "taking over" and its console continues
```

`tools/m6-failover.sh` does this automatically and checks that the guest's output has no repeated or missing lines across the takeover.

## What the measurements say

Three ways to save the queue state of the virtio disk (n = number of queues the guest turned on):

| Format | What is saved | Size |
|---|---|---|
| v0 | All 1,024 possible queues, like QEMU does | 31,778 bytes, always |
| v1 | Only the queues the guest enabled | 36 + 33n bytes |
| v2 | v1 without fields that can be read back from guest memory | 16 + 28n bytes |

With one queue in use, v1 is 0.2% of v0, and saving it takes about 14 ns instead of 3 µs. All 18 tested combinations (1–8 vCPUs, three formats, with and without `EVENT_IDX`) came back working after restore. For the mini Remus, the guest pauses 0.2–0.5 ms per copy, and console output waits on average about half the copy interval.

Details, the field-by-field reasoning and the full tables are in [docs/snapshot-format.md](docs/snapshot-format.md) and [docs/remus.md](docs/remus.md) (written in Traditional Chinese). The numbers come from single runs on one machine.

`tools/m5-experiment.sh` reruns the snapshot table.

### Compared with QEMU, Cloud Hypervisor and Firecracker

[docs/vmm-comparison.md](docs/vmm-comparison.md) puts the four side by side. In short:

- QEMU really does save a fixed 1,024 queues: every virtio 1.x device writes 1,024 pairs of ring addresses (16 KB), whether or not the queues exist.
- Cloud Hypervisor (v55.0, built and run here) saves every queue the device has, including ones the guest never turned on, but caps the virtio-blk queue count at the vCPU count. Like mini-vmm's v2, it does not save the ring indices: it waits for in-flight disk requests to finish when pausing, then rebuilds the indices from guest memory on restore.
- In both Cloud Hypervisor and mini-vmm, more than 99% of snapshot time is writing guest memory; collecting and serializing all device and CPU state takes under 4 ms, JSON included. Saving the full VM 8 times a second is about the limit, which is why Remus-style checkpoints only send changed pages.
- Cloud Hypervisor pull request #9115, merged on 2026-12-07 after v55.0, adds delta snapshots: after a copy-on-write restore, it writes only the pages the guest changed since then. On a 512 MiB guest that paused the guest 14–79 ms instead of 306–2099 ms for a full snapshot, and restoring from base + delta brought back the same file contents. Each delta covers everything changed since the base, not since the previous delta.

`tools/cloud-hypervisor/` has the scripts used for those runs.

## Code layout

| File | What it does |
|---|---|
| `src/vm.c` | Opens `/dev/kvm`, guest memory, vCPUs, in-kernel interrupt controllers, dirty page log |
| `src/x86.c` | Real mode and long mode setup, CPUID, local APIC |
| `src/linux.c` | Loads a bzImage and initrd, fills in `boot_params` |
| `src/acpi.c` | Builds the ACPI tables (MADT for CPUs, DSDT for the serial port and virtio devices) |
| `src/serial.c` | 16550 UART for the console |
| `src/virtio.c` | virtio-mmio registers and split virtqueue handling |
| `src/blk.c` | virtio-blk backed by a raw image file |
| `src/virtio_state.c` | The v0 / v1 / v2 queue state formats |
| `src/snapshot.c` | Saves and restores vCPUs, interrupt controllers, memory and devices |
| `src/remus.c` | Mini Remus: checkpoints to a backup, output buffering, takeover |
| `src/main.c` | Command line, vCPU threads, pausing, console keys |
| `guest/` | The real mode and long mode test guests, and `/init` for the initramfs |
| `tools/` | initramfs builder and the experiment scripts |

## Limits

- x86-64 only, one memory slot, no PCI. The only devices are the serial port and virtio-blk.
- Snapshots restore on the same machine only; CPU features are not normalized between hosts.
- The disk file is not part of a snapshot.
- Mini Remus refuses to run with a disk: disk writes are not copied to the backup.

## References

- KVM API: https://docs.kernel.org/virt/kvm/api.html
- Linux x86 boot protocol: https://docs.kernel.org/arch/x86/boot.html
- virtio specification: https://docs.oasis-open.org/virtio/virtio/
- kvmtool and Firecracker, used to check details of device and boot setup
- Remus: High Availability via Asynchronous Virtual Machine Replication (NSDI 2008)
