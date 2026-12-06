# Snapshot 格式與 virtqueue 狀態量測

這份文件記錄 mini-vmm 的 snapshot 存了什麼、virtqueue 狀態的三種存法，以及實際量到的大小和時間。
問題只有一個：**一個 virtio 裝置的 virtqueue 狀態，最少要存哪些東西？**

## 怎麼用

```bash
make run-linux VCPUS=4 FORMAT=v1      # 開機，console 按 Ctrl-A s 存 snapshot 並結束
make run-restore FORMAT=v1            # 用新的程序還原，guest 從存的那一刻繼續跑
tools/m5-experiment.sh "1 2 4 8" "v0 v1 v2"   # 重跑下面的實驗表
```

console 按鍵：Ctrl-A s 存檔後結束、Ctrl-A c 存檔後繼續、Ctrl-A d 印出每個 queue 的狀態、Ctrl-A x 離開。

## snapshot 目錄

| 檔案 | 內容 |
|---|---|
| `mem.bin` | guest RAM，檔案大小等於 RAM，但全零的頁面不寫、留成檔案空洞（1 GiB 的新開機 guest 實際只寫約 95 MB）。還原時用 `mmap(MAP_PRIVATE)` 對應，用到哪一頁才讀哪一頁，guest 寫入不會改到檔案 |
| `vmstate.bin` | 8 bytes magic `MVMMSNP1`、版本、virtqueue 格式，接著是一串 `[id][instance][length][payload]` 區段 |

`vmstate.bin` 的區段：

| id | 名稱 | 內容 |
|---|---|---|
| 1 | config | RAM 大小、vCPU 數、磁碟路徑、offer 的 queue 數、有沒有 EVENT_IDX（還原時先照這個把機器建起來） |
| 2 | irqchip | `KVM_GET_IRQCHIP`：PIC master、PIC slave、IOAPIC 各一段 |
| 3 | pit | `KVM_GET_PIT2` |
| 4 | clock | `KVM_GET_CLOCK` |
| 5 | vcpu | 每顆 vCPU 一段：mp_state、regs、sregs、xsave、xcrs、debugregs、lapic、vcpu_events、MSR |
| 6 | serial | 8250 的暫存器和還沒被讀走的輸入 |
| 7 | virtio | virtio-blk 的 transport 和 virtqueue 狀態，格式見下一節 |

vCPU 還原順序照 QEMU 的 `kvm_arch_put_registers()`：regs → xsave → xcrs → sregs → MSR → vcpu_events → mp_state → lapic → TSC deadline MSR → debugregs。
TSC deadline 要等 LAPIC 設成 TSC-deadline 模式之後才能寫，所以從 MSR 批次裡拿出來最後才設。

## virtqueue 狀態的三種格式

| 格式 | 存什麼 | 大小（n = 啟用的 queue 數） |
|---|---|---|
| v0 | QEMU 風格：固定存 `VIRTIO_QUEUE_MAX` = 1024 個 queue，不管有沒有用 | 34 + 31 × 1024 = **31778 bytes**（固定） |
| v1 | 碩論方法：只存 `QueueReady == 1` 的 queue，每筆多一個 queue index | 36 + 33n |
| v2 | v1 再拿掉可以重建的欄位 | 16 + 28n |

v0 不是 QEMU 實際的位元組格式，只是重現「固定存到 1024 個」這件事，其他欄位跟 v1 一樣，方便只比較這一個變因。

### 欄位分類（split ring，virtio-mmio）

| 欄位 | v0/v1 | v2 | 為什麼 |
|---|---|---|---|
| driver features、status、InterruptStatus、ConfigGeneration | 存 | 存 | 只有裝置知道。InterruptStatus 漏掉的話，guest 會永遠等不到中斷 |
| device features | 存 | 不存 | 由 VMM 設定決定（`-q`、`-E`），還原時重新算一次 |
| DeviceFeaturesSel、DriverFeaturesSel、QueueSel | 存 | 不存 | 只在 driver 初始化時有意義；v2 在 status 還沒到 DRIVER_OK 時會警告 |
| QueueNum、desc/avail/used 位址 | 存 | 存 | driver 透過 MMIO 寫進來，guest 記憶體裡沒有固定位置可以讀回 |
| QueueReady | 存 | 不存（有存就代表 ready） | v2 只存啟用的 queue |
| `used_idx` | 存 | 不存 | 就是 guest 記憶體裡的 `used->idx`，還原時讀回來 |
| `last_avail_idx` | 存 | 不存 | 裝置已經 drain 的話等於 `used->idx` |
| QueueNumMax | 不存 | 不存 | VMM 設定 |

**drain 的前提**：mini-vmm 的 virtio-blk 在 vCPU 寫 QueueNotify 時就同步把 request 做完。
暫停時每顆 vCPU 都已經離開 `KVM_RUN`，所以一定沒有做到一半的 request，`last_avail_idx == used_idx` 永遠成立。
v2 存檔前會檢查這件事，不成立就拒絕存檔。真正非同步的裝置（例如 QEMU 用 AIO 的 virtio-blk）要先等 in-flight request 做完，或改存 in-flight request 清單。

**打開 EVENT_IDX 之後**：裝置每處理完一批，會把 `last_avail_idx` 寫到 used ring 最後面的 `avail_event`。
所以 `last_avail_idx` 本來就在 guest 記憶體裡，不靠 drain 也讀得回來（只差裝置拿了 request 但還沒寫 `avail_event` 的那一小段時間）。
v2 還原時會比對 `avail_event` 和重建出來的值，下面的實驗沒有出現不一致。
是否該送中斷要看 `used_event`，它也在 guest 記憶體裡；mini-vmm 每批都重新計算，沒有額外狀態（QEMU 有 `signalled_used`，還原時直接設成無效）。

## 量測結果

環境：Windows 11 + WSL2（kernel 6.18），AMD Zen 5（family 1a），guest 是 WSL2 自帶的 kernel，256 MiB RAM。
virtio-blk offer 16 個 queue，Linux driver 會用 `min(16, vCPU 數)` 個，所以 vCPU 數 = 啟用的 queue 數。
時間是同一個呼叫重複 20000 次的平均，每個組合只跑一次，個位數 ns 的差異是雜訊。

| vCPUs | queues（啟用/offer） | 格式 | 裝置狀態 (bytes) | 存 (ns) | 讀回 (ns) | JSON (bytes) | JSON 存 (ns) | 還原後正常 |
|---|---|---|---|---|---|---|---|---|
| 1 | 1/16 | v0 | 31778 | 3092 | 2110 | 305 | 325 | yes |
| 1 | 1/16 | v1 | 69 | 14 | 12 | 305 | 227 | yes |
| 1 | 1/16 | v2 | 44 | 17 | 11 | 305 | 235 | yes |
| 2 | 2/16 | v0 | 31778 | 3569 | 2468 | 423 | 533 | yes |
| 2 | 2/16 | v1 | 102 | 29 | 13 | 423 | 792 | yes |
| 2 | 2/16 | v2 | 72 | 35 | 10 | 423 | 561 | yes |
| 4 | 4/16 | v0 | 31778 | 3492 | 2300 | 653 | 655 | yes |
| 4 | 4/16 | v1 | 168 | 21 | 19 | 653 | 613 | yes |
| 4 | 4/16 | v2 | 128 | 19 | 24 | 653 | 740 | yes |
| 8 | 8/16 | v0 | 31778 | 3302 | 2410 | 1117 | 1298 | yes |
| 8 | 8/16 | v1 | 300 | 42 | 33 | 1119 | 1398 | yes |
| 8 | 8/16 | v2 | 240 | 24 | 37 | 1117 | 1092 | yes |

打開 EVENT_IDX（`-E`）：

| vCPUs | queues | 格式 | 裝置狀態 (bytes) | 存 (ns) | 讀回 (ns) | 還原後正常 |
|---|---|---|---|---|---|---|
| 1 | 1/16 | v1 | 69 | 13 | 7 | yes |
| 1 | 1/16 | v2 | 44 | 16 | 9 | yes |
| 4 | 4/16 | v1 | 168 | 23 | 22 | yes |
| 4 | 4/16 | v2 | 128 | 36 | 30 | yes |
| 8 | 8/16 | v1 | 300 | 40 | 38 | yes |
| 8 | 8/16 | v2 | 240 | 43 | 39 | yes |

「還原後正常」的意思：snapshot 前寫進磁碟的檔案 md5 一致，還原後可以再寫入、清掉 page cache 後讀回來。

### 看得出來的事

- v0 的大小和時間跟啟用幾個 queue 無關，永遠是 31778 bytes、約 3 µs。v1 跟著啟用的 queue 數線性成長，1 個 queue 時只有 v0 的 0.2%。
- v2 比 v1 每個 queue 少 5 bytes、header 少 20 bytes，時間差不多。真正大的差距在 v0 → v1。
- JSON 存的是 v1 的內容，大小約 4～5 倍，序列化時間約 15～35 倍。
- 放在整份 snapshot 裡看：4 vCPU 時 `vmstate.bin` 是 34510 bytes，其中 vCPU 狀態佔 32384 bytes（每顆 8096），v1 的裝置狀態只有 168 bytes；換成 v0 的話，裝置狀態幾乎跟全部 vCPU 狀態一樣大。
- 整份 snapshot 的時間主要花在寫出 256 MiB 的 `mem.bin`（量這張表時是整份寫出，約 0.2～1.5 秒，看 WSL2 的 I/O 狀況；後來改成跳過全零頁面，見 [vmm-comparison.md](vmm-comparison.md)）。還原只要 2～6 ms，因為記憶體是 lazy 載入。
  高頻 checkpoint（Remus）只送 dirty page，記憶體那塊會變小，裝置狀態的比重就變大，這時 v0 和 v1 的差距才真正有感。

## 已知限制

- 磁碟內容不在 snapshot 裡（跟 Firecracker 一樣，磁碟是外部檔案）。snapshot 之後如果讓 guest 繼續寫，再還原舊的 snapshot，磁碟會跟記憶體對不上。
- 只能還原在同一台機器、同一個 KVM 上。CPUID 和 MSR 清單沒有做跨主機的正規化。
