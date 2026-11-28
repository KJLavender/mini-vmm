# 迷你版 Remus

Remus（NSDI 2008）的做法是：主機（primary）每隔幾十毫秒把 VM 的狀態送到備援機（backup）。
VM 在兩次 checkpoint 之間照常執行，但它對外的輸出要等這一輪 checkpoint 被 backup 確認之後才放出去。
這樣 primary 突然掛掉時，backup 從最後一次確認的狀態接手，外面看到的輸出不會重複，也不會出現「看過了但 backup 不知道」的內容。

mini-vmm 在同一台機器上用兩個程序模擬：

```bash
# 終端機 1：backup 先等著
build/mini-vmm backup /tmp/remus.sock /tmp/remus-dir
# 終端機 2：primary 開機，每 50 ms checkpoint 一次
build/mini-vmm linux -k "$KERNEL" -i build/initramfs.cpio.gz -m 256 -R /tmp/remus.sock -I 50
# 把 primary kill -9 之後，backup 會自己接手，console 接著用
tools/m6-failover.sh 50 1 12   # 自動跑一次並檢查輸出
```

## 怎麼做的

| 步驟 | 實作 |
|---|---|
| 第 0 輪 | 暫停 VM，打開 `KVM_MEM_LOG_DIRTY_PAGES`，把整份 RAM 和 vmstate 送過去 |
| 之後每一輪 | 暫停 → `KVM_GET_DIRTY_LOG` 拿到這一輪寫過的頁面 → 複製這些頁面和 vmstate → 恢復執行 → 才開始傳送 |
| 輸出暫存 | UART 輸出不直接寫到 stdout，先放在緩衝區；暫停時把這一輪的輸出切出來，等 backup 回 ack 才寫出去 |
| backup | 收到的頁面和 vmstate 先放在暫存區，收到 COMMIT 才套用到 `mem.bin` 並換掉 `vmstate.bin`，然後回 ack |
| 接手 | 連線斷掉時，丟掉沒有 COMMIT 的暫存資料，用跟 `mini-vmm restore` 一樣的流程從最後一輪接著跑 |

VM 在傳送期間是繼續執行的（Remus 的 speculative execution），所以 guest 停下來的時間只有「找 dirty page + 複製 + 存 vmstate」。

## 結果

環境同 `docs/snapshot-format.md`。guest 每 0.2 秒印一行 `SEQ<n>`，12 秒後 `kill -9` primary。
表格的數字是 primary 被 kill 前最後 50 輪的平均。

| 間隔 | vCPUs | guest 暫停（平均/最大） | 每輪 dirty pages | 每輪傳送量 | vmstate | 傳送到 ack | 輸出延遲（平均/最大） | 接手後 SEQ |
|---|---|---|---|---|---|---|---|---|
| 20 ms | 1 | 0.22 / 0.49 ms | 42.7 | 185 KB | 9957 B | 0.43 ms | 11.5 / 19.6 ms | 34 → 35，無重複無跳號 |
| 50 ms | 2 | 0.43 / 0.92 ms | 118.7 | 505 KB | 18065 B | 0.68 ms | 25.0 / 50.4 ms | 35 → 36，無重複無跳號 |
| 100 ms | 1 | 0.36 / 0.85 ms | 145.0 | 605 KB | 9957 B | 1.55 ms | 57.2 / 106.7 ms | 34 → 35，無重複無跳號 |

第 0 輪送整份 256 MiB 約 0.5 秒，這段時間 guest 是停住的。

### 看得出來的事

- **輸出延遲就是碩論 3-2 節的 Packet Output Queuing Delay**：平均大約是間隔的一半，最大值大約等於間隔加上傳送時間。
  想讓延遲變小只能縮短間隔，代價是 checkpoint 次數變多。
- guest 每輪只停 0.2～0.5 ms，因為 dirty page 很少，而且傳送不在暫停期間做。
- vmstate 每輪都整份送（1 vCPU 約 10 KB，2 vCPU 約 18 KB），大部分是 vCPU 狀態（每顆約 8 KB，其中 xsave 和 MSR 佔大宗）。
  20 ms 間隔時，vmstate 佔每輪傳送量的 5%。
- **回扣 snapshot 的量測**：這組實驗沒有 virtio-blk（原因見下面），但可以用 [snapshot-format.md](snapshot-format.md) 量到的大小估算。
  如果裝置狀態用 v0（固定 31778 bytes），每輪會多送約 31 KB，20 ms 間隔時大約讓每輪傳送量增加 17%，而且每秒要多做 50 次、每次約 3 µs 的序列化；
  用 v1 的話只有幾十到幾百 bytes。這是計算值，不是實測。

## 已知限制

- **不支援 virtio-blk**（`-R` 搭配 `-d` 會直接拒絕）。原因有兩個：
  1. virtio-blk 讀磁碟時是 VMM 直接把資料寫進 guest RAM，KVM 的 dirty log 只記錄 guest 自己的寫入，這些頁面不會被送出去。
  2. primary 的磁碟寫入會直接寫到檔案，backup 接手時磁碟可能比記憶體新。真正的 Remus 會把磁碟寫入也送到 backup，等 COMMIT 才寫入。
- primary 收到 ack 之後、還沒把輸出寫出去之前就掛掉的話，那一輪的輸出會遺失。真正的 Remus 處理的是網路封包，遺失的封包會靠 TCP 重送補回；console 沒有這種機制。
- primary 和 backup 在同一台機器上，用 UNIX socket 傳資料。量到的傳送時間沒有網路延遲，是「沒有其他開銷時的下限」。
- vmstate 每輪都整份送，沒有做差異比對。
