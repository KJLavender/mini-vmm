# mini-vmm

[English](README.md) | **繁體中文**

一個用 C 寫、直接建在 Linux KVM 上的小型 VMM（virtual machine monitor，虛擬機器監控程式）。VMM 就是負責「開出一台虛擬機」的程式：幫 guest 準備記憶體和 CPU、假裝成它的硬體、讓它跑起來。QEMU、Firecracker、Cloud Hypervisor 都是 VMM；這個大約 3,800 行，是拿來學習用的。

它可以把 Linux kernel 開到 shell、給 guest 一顆有多個 queue 的 virtio 磁碟、把整台 VM 存到檔案再用新的程序接著跑，也可以讓一個備援程序隨時保有 VM 的副本，主程序被殺掉時由備援接手。

背後真正想回答的問題很小：**存一個 virtio 裝置的時候，它的 queue 狀態到底哪些需要存？** 量測結果在 `docs/` 資料夾。

## 做得到的事

| 步驟 | 可以試什麼 |
|---|---|
| real mode guest | 幾個 byte 的 16 位元程式透過 I/O port 印出 `Hello from guest` |
| 64 位元 guest | VMM 自己建 page table 和 GDT，guest 一開始就在 long mode |
| 開機 Linux | 用 bzImage 加 initramfs 開到 busybox shell，console 走序列埠。VMM 自己產生 ACPI 表，讓 guest 看得到多顆 CPU |
| virtio-blk | 最多 16 個 queue 的 virtio-mmio 磁碟。Linux 每顆 CPU 用一個 queue，所以 4 顆 vCPU 就會用 4 個 queue |
| snapshot / restore | 按 Ctrl-A s 存檔並結束；`mini-vmm restore` 用新程序接著跑。queue 狀態有三種存法（見下面） |
| 迷你版 Remus | 每 20～100 ms 把 VM 複製到備援程序一次。console 輸出要等備援收到對應的副本才放出去。主程序被殺掉，備援接著跑 |

virtio 是虛擬機和虛擬磁碟、虛擬網卡溝通的標準方式。virtqueue 是放在 guest 記憶體裡的環狀緩衝區，guest 的 driver 和裝置透過它傳遞 request。

## 需要什麼

- 有 `/dev/kvm` 的 x86-64 Linux。開發和測試環境是 Windows 11 + WSL2（Ubuntu，kernel 6.18），有開巢狀虛擬化，CPU 是 AMD Zen 5。
- `gcc`、`make`、GNU `as`/`ld`、`python3`、`mkfs.ext4`。
- 一個靜態連結的 busybox，放在 `vendor/busybox` 或 `PATH` 裡（Ubuntu：`apt install busybox-static`）。repo 裡沒有附。
- guest kernel。Makefile 預設用 WSL2 自帶的 kernel（`/mnt/c/Program Files/WSL/tools/kernel`）。其他系統請傳 `KERNEL=/path/to/bzImage`，kernel 需要開 `CONFIG_ACPI`、`CONFIG_VIRTIO_MMIO`、`CONFIG_VIRTIO_BLK`、`CONFIG_SERIAL_8250`、`CONFIG_BLK_DEV_INITRD`。

## 編譯和執行

```bash
make                    # 編出 build/mini-vmm 和兩個小測試 guest
make run-m1             # real mode：印出 "Hello from guest"
make run-m2             # long mode：印出 "Hello from 64-bit long mode"
make run-linux VCPUS=4  # 開 Linux，附一顆 64 MiB 的 ext4 磁碟當 /dev/vda
```

在 Linux console 裡：

| 按鍵 | 效果 |
|---|---|
| Ctrl-A s | 把 snapshot 存到 `SNAPDIR`（預設 `/tmp/mini-vmm-snap`）然後結束 |
| Ctrl-A c | 存 snapshot，VM 繼續跑 |
| Ctrl-A d | 印出每個 virtqueue 的狀態 |
| Ctrl-A x | 離開 |

在 guest 裡用 `mount -t ext4 /dev/vda /mnt` 掛上磁碟，`reboot -f` 關掉 VM。

```bash
make run-restore        # 用新的程序接著跑剛剛存的 VM
```

兩個指令都可以加 `FORMAT=v0|v1|v2` 選 queue 狀態的格式。直接執行 `build/mini-vmm` 不加參數會列出所有選項。

### 迷你版 Remus

```bash
build/mini-vmm backup /tmp/remus.sock /tmp/remus-dir &
build/mini-vmm linux -k "$KERNEL" -i build/initramfs.cpio.gz -m 256 -R /tmp/remus.sock -I 50
# 用 kill -9 殺掉 primary；backup 會印出 "taking over"，console 接著可以用
```

`tools/m6-failover.sh` 會自動跑一次，並檢查接手前後 guest 的輸出沒有重複或缺行。

## 量到了什麼

virtio 磁碟的 queue 狀態有三種存法（n = guest 啟用的 queue 數）：

| 格式 | 存什麼 | 大小 |
|---|---|---|
| v0 | 像 QEMU 一樣，1,024 個可能的 queue 全部存 | 永遠是 31,778 bytes |
| v1 | 只存 guest 有啟用的 queue | 36 + 33n bytes |
| v2 | v1 再拿掉能從 guest 記憶體讀回來的欄位 | 16 + 28n bytes |

只用 1 個 queue 時，v1 的大小是 v0 的 0.2%，存一次大約 14 ns，v0 要 3 µs。測過的 18 種組合（1～8 顆 vCPU、三種格式、有沒有開 `EVENT_IDX`）還原後都正常。迷你版 Remus 每複製一次，guest 停 0.2～0.5 ms；console 輸出平均要等大約半個複製間隔。

細節、每個欄位為什麼要存或不存、完整的表格在 [docs/snapshot-format.md](docs/snapshot-format.md) 和 [docs/remus.md](docs/remus.md)。數字是同一台機器上各跑一次的結果。

`tools/m5-experiment.sh` 可以重跑 snapshot 那張表。

### 跟 QEMU、Cloud Hypervisor、Firecracker 比

[docs/vmm-comparison.md](docs/vmm-comparison.md) 把四個放在一起比。簡單講：

- QEMU 確實固定存 1,024 個 queue：每個 virtio 1.x 裝置都會寫出 1,024 組 ring 位址（16 KB），不管那些 queue 存不存在。
- Cloud Hypervisor（v55.0，在這台機器上編譯並實際跑過）會存裝置所有的 queue，包括 guest 從來沒啟用的，但它規定 virtio-blk 的 queue 數不能超過 vCPU 數。它跟 mini-vmm 的 v2 一樣不存 ring index：暫停時先等磁碟 request 做完，還原時再從 guest 記憶體重建。
- 不管 Cloud Hypervisor 還是 mini-vmm，snapshot 超過 99% 的時間都在寫記憶體；收集並序列化所有裝置和 CPU 的狀態不到 4 ms，JSON 也包含在內。整台 VM 完整存一次，一秒最多大約 8 次，所以 Remus 這類 checkpoint 只送有改過的頁面。
- Cloud Hypervisor 的 PR #9115（2026-12-07 合併，在 v55.0 之後）加了 delta snapshot：用 copy-on-write 還原之後，只寫出 guest 改過的頁面。512 MiB 的 guest 停 14～79 ms，full snapshot 要 306～2099 ms；用 base + delta 還原後，檔案內容一樣。每份 delta 都是相對 base 的全部改動，不是相對上一份 delta。

這些實驗用的腳本在 `tools/cloud-hypervisor/`。

## 程式結構

| 檔案 | 做什麼 |
|---|---|
| `src/vm.c` | 開 `/dev/kvm`、guest 記憶體、vCPU、kernel 內建的中斷控制器、dirty page 記錄 |
| `src/x86.c` | real mode 和 long mode 設定、CPUID、local APIC |
| `src/linux.c` | 載入 bzImage 和 initrd，填 `boot_params` |
| `src/acpi.c` | 產生 ACPI 表（MADT 描述 CPU，DSDT 描述序列埠和 virtio 裝置） |
| `src/serial.c` | console 用的 16550 UART |
| `src/virtio.c` | virtio-mmio 暫存器和 split virtqueue 處理 |
| `src/blk.c` | 用映像檔當後端的 virtio-blk |
| `src/virtio_state.c` | v0 / v1 / v2 三種 queue 狀態格式 |
| `src/snapshot.c` | 存和還原 vCPU、中斷控制器、記憶體、裝置 |
| `src/remus.c` | 迷你版 Remus：複製到備援、輸出暫存、接手 |
| `src/main.c` | 命令列、vCPU 執行緒、暫停 VM、console 按鍵 |
| `guest/` | real mode 和 long mode 的測試 guest，以及 initramfs 的 `/init` |
| `tools/` | initramfs 打包工具和實驗腳本 |

## 限制

- 只支援 x86-64、一個記憶體區段，沒有 PCI。裝置只有序列埠和 virtio-blk。
- snapshot 只能在同一台機器上還原，沒有處理不同主機之間的 CPU 功能差異。
- 磁碟檔案不包含在 snapshot 裡。
- 迷你版 Remus 不能搭配磁碟使用，因為磁碟寫入沒有複製到備援。

## 參考資料

- KVM API：https://docs.kernel.org/virt/kvm/api.html
- Linux x86 boot protocol：https://docs.kernel.org/arch/x86/boot.html
- virtio 規格：https://docs.oasis-open.org/virtio/virtio/
- kvmtool 和 Firecracker：對照裝置和開機設定的細節
- Remus: High Availability via Asynchronous Virtual Machine Replication（NSDI 2008）
