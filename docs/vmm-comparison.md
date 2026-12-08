# 四個 VMM 怎麼存 virtqueue 狀態

把 QEMU、Cloud Hypervisor、Firecracker 和 mini-vmm 放在一起比：存 virtio 裝置時，queue 的狀態存了什麼、存幾份、ring index 怎麼處理。
Cloud Hypervisor 的部分有實際跑過；QEMU 和 Firecracker 是讀原始碼。

| 版本 | 怎麼看的 |
|---|---|
| QEMU | `master`（2026-11 抓的 `hw/virtio/virtio.c`），只讀程式碼 |
| Cloud Hypervisor | v55.0，在本機編譯並實際 snapshot / restore |
| Firecracker | `main` 的 `src/vmm/src/devices/virtio/persist.rs`，只讀程式碼 |
| mini-vmm | 本 repo |

## 對照表

| | QEMU | Cloud Hypervisor | Firecracker | mini-vmm v1 / v2 |
|---|---|---|---|---|
| 存哪些 queue | 主區段：裝置有的 queue（遇到 `vring.num == 0` 就停）；`virtio/virtqueues` subsection：**固定 1024 個** | 裝置有的全部 queue，不管 guest 有沒有啟用 | 裝置有的全部 queue | 只存 guest 啟用的（`QueueReady == 1`） |
| 每個 queue 的欄位 | 主區段：`num`、desc 位址、`last_avail_idx`；subsection：avail、used 位址 | `max_size`、`size`、`ready`、desc / avail / used 位址 | `max_size`、`size`、`ready`、三個位址、`next_avail`、`next_used`、`num_added` | v1：`num`、`ready`、三個位址、`last_avail_idx`、`used_idx`；v2：`num` 和三個位址 |
| ring index | 存 `last_avail_idx`；`used_idx`、`shadow_avail_idx` 載入時從 guest 記憶體讀，`inuse` = 兩者相減 | **完全不存**；載入時 `next_avail` = `next_used` = guest 記憶體裡的 `used->idx` | 全部存，載入時直接設回去 | v1 存；v2 不存，載入時從 `used->idx` 重建 |
| 有沒有 drain | 不一定：`inuse` 可以不是 0，有些裝置會另外存還沒做完的 request | 有：virtio-blk 的 `pause()` 先 `wait_for_active_requests()` | （沒有細看） | 一定是：request 在 QueueNotify 時同步做完 |
| 格式 | 二進位 VMState | JSON，而且每個元件的狀態先轉成 JSON 字串再包進外層 JSON | 二進位 | 二進位 TLV |
| 每個 queue 大約 | subsection 每個 16 bytes × 1024 = **16 KB 固定** | 約 105 bytes（JSON） | — | v1 33 bytes、v2 28 bytes |

幾個要注意的地方：

- **QEMU 的「固定存 1024 個」是真的**：`vmstate_virtio_virtqueues` 用 `VMSTATE_STRUCT_VARRAY_POINTER_KNOWN(vq, ..., VIRTIO_QUEUE_MAX, ...)`，只要裝置 offer `VIRTIO_F_VERSION_1` 就會存。
  每筆只有 avail 和 used 兩個位址，所以實際固定是 16 KB。另一個同樣固定 1024 個的 `virtio/ringsize` subsection，現在的 `needed()` 永遠回 false，已經不會存了。
  mini-vmm 的 v0（31778 bytes）是「QEMU 風格」，每筆放了更多欄位，比 QEMU 實際的大。
- **Cloud Hypervisor 跟 mini-vmm v2 的想法一樣**：不存 ring index，靠「暫停前先把 request 做完」讓 `next_avail` 等於 `used->idx`。差別在於 Cloud Hypervisor 的 virtio-blk 是非同步的，所以 pause 時要主動等；mini-vmm 的是同步的，暫停時自然就清空了。
- **Cloud Hypervisor 存了沒啟用的 queue**：開 4 顆 vCPU、`num_queues=4`，guest 用 `virtio_blk.num_request_queues=1` 只啟用 1 個，`state.json` 裡還是 4 筆（1 筆 `ready:true`）。
  預設附帶的 virtio-rng 因為 guest 沒有載入 driver，它唯一的 queue 也是 `ready:false` 但照樣存。
  不過 Cloud Hypervisor 規定 virtio-blk 的 `num_queues` 不能超過 vCPU 數（`Queue count (16) must not exceed boot vCPUs (4)`），所以浪費的量本來就小，不像 QEMU 固定 1024。

## Cloud Hypervisor 的 state.json 裡有什麼

4 vCPU、256 MiB、一顆 4 queue 的 virtio-blk，`state.json` 共 89659 bytes：

| 元件 | 在檔案裡 (bytes) |
|---|---|
| 每顆 vCPU（cpu-manager/0..3） | 約 18,300 × 4 |
| 最上層（VM 本身） | 6048 |
| memory-manager | 1436 |
| device-manager | 1385 |
| virtio-blk 的 PCI 設定空間 | 863 |
| **virtio-blk 的 transport 狀態（含 4 個 queue）** | **619** |
| virtio-blk 裝置本身（路徑、features、config） | 600 |
| 其他（MSI-X、IOAPIC、CMOS、serial、rng …） | 其餘 |

- vCPU 狀態佔了 82%。同樣的資料在 mini-vmm 的二進位格式裡每顆約 8 KB，JSON 約是兩倍多。
- 因為「JSON 字串包 JSON」，引號都要跳脫，每個元件在檔案裡大約比本身大 10%（例如 vCPU 0：16706 → 18282 bytes）。
- virtio-blk 的 queue 狀態只有幾百 bytes，在整份狀態裡不到 1%。

## snapshot / restore 時間

2 vCPU，snapshot 寫到 WSL2 的 ext4 磁碟。每組只跑一次，寫檔時間受 WSL2 的 I/O 影響很大。

| VMM | RAM (MiB) | snapshot 總時間 (ms) | 收集狀態 + 序列化 (ms) | 寫檔 (ms) | 狀態檔大小 (bytes) | restore copy (ms) | restore ondemand (ms) | restore copyonwrite (ms) |
|---|---|---|---|---|---|---|---|---|
| Cloud Hypervisor | 256 | 149 | 3.46 | 145.5 | 53091 | 287 | 51 | 47 |
| mini-vmm | 256 | 697 | 0.80 | 696.1 | 18228 | – | – | 3.4 |
| Cloud Hypervisor | 1024 | 2699 | 0.56 | 2698.4 | 53077 | 1586 | 39 | 38 |
| mini-vmm | 1024 | 1670 | 1.00 | 1668.8 | 18228 | – | – | 3.4 |
| Cloud Hypervisor | 2048 | 2003 | 0.37 | 2002.6 | 53078 | 3805 | 41 | 34 |
| mini-vmm | 2048 | 3592 | 0.70 | 3590.9 | 18228 | – | – | 3.3 |

- Cloud Hypervisor 的「收集狀態 + 序列化」是 log 裡 `snapshotting` 到 `snapshotted` 兩個事件的間隔；mini-vmm 是總時間減掉寫記憶體的時間。
- **兩邊都超過 99% 的時間在寫記憶體檔**。JSON 對整份 snapshot 的時間幾乎沒有影響。
- restore：Cloud Hypervisor 預設的 `copy` 會先把整份記憶體讀進來，時間跟著 RAM 變大；`ondemand`（userfaultfd）和 `copyonwrite`（`MAP_PRIVATE` 對應檔案）都固定在 35～50 ms。
  mini-vmm 用的就是 copyonwrite 的做法。兩邊量的終點不一樣：Cloud Hypervisor 是從啟動程序到 API 回報 `Running`（每 10 ms 查一次），mini-vmm 是程序內從讀檔到狀態全部設好，所以 3 ms 和 40 ms 不能直接比。
- Cloud Hypervisor 只有在 guest 記憶體是檔案備份的共享記憶體（`shared=on`）時，才會用 `SEEK_HOLE` 寫稀疏檔；預設的匿名記憶體跟 mini-vmm 一樣整份寫出。

## 高頻 checkpoint

256 MiB、2 vCPU，snapshot 寫到 tmpfs（最好的情況）：

| 做法 | guest 每次停多久 |
|---|---|
| Cloud Hypervisor 連續 20 次 pause → snapshot → resume | 平均 128 ms（118～174） |
| mini-vmm 連續 10 次 Ctrl-A c（完整 snapshot 後繼續） | 平均 174 ms（135～465） |
| mini-vmm 迷你版 Remus（只送 dirty page，見 [remus.md](remus.md)） | 平均 0.2～0.5 ms |

- 用 snapshot API 做 checkpoint，每次都要寫出整份記憶體，256 MiB 時一秒最多大約 8 次，離 Remus 的 25～50 ms 間隔差很遠。瓶頸是記憶體，不是裝置狀態的序列化。
- 要做到幾十毫秒一次，一定要只送 dirty page。Cloud Hypervisor 的 live migration 有 dirty page 追蹤，但 snapshot API 沒有增量模式。
- 等記憶體只送 dirty page 之後，裝置狀態的比重才會變大。這時候 QEMU 固定 16 KB 的 virtqueue subsection，在 Remus 20 ms 一輪、每輪約 185 KB 的傳送量裡大約佔 9%（用 [remus.md](remus.md) 的數字估算，不是實測）。

## 其他觀察

- Cloud Hypervisor restore 後 guest 印出 `random: crng reseeded due to virtual machine fork`：它的 VMGenID 裝置會通知 guest「你被複製了」，guest 因此重新產生亂數種子。mini-vmm 沒有這個裝置，同一份 snapshot 還原多次，guest 的亂數狀態會一樣（〈Restoring Uniqueness in MicroVM Snapshots〉講的就是這個問題）。
- v55 加入了 `memory_restore_mode=copyonwrite`，做法跟 mini-vmm 的 restore 一樣。

## offload snapshot daemon（v53 起）

offload 的意思是：Cloud Hypervisor 不自己寫檔，而是透過 live migration 的協定把 snapshot 交給另一個程序（`offload_daemon`）。
記憶體不經過 socket 複製，而是用 `SCM_RIGHTS` 把每個記憶體區段的 memfd 直接交給 daemon，所以 guest 記憶體必須是 `shared=on`。

256 MiB、2 vCPU、記憶體 `shared=on`，各做 5 次，寫到 tmpfs：

| 做法 | guest 停多久（平均，最小～最大） | 說明 |
|---|---|---|
| A. 一般 file snapshot | 71 ms（53～125） | `shared=on` 時用 `SEEK_HOLE` 跳過沒用過的頁面：`memory-ranges` 帳面 256M，實際只寫了 95M |
| B. offload 到 daemon（`memory_mode=memfds,preserve_source=on`） | 75 ms（62～121） | 要等 `migration-finished` 事件才能 resume；daemon 在 80 ms 時寫完 |
| 參考：一般 file snapshot，匿名記憶體（上一節） | 128 ms | 沒有 `shared=on`，整份寫出 |

從 daemon 還原：

| 模式 | 到 `Running` | guest 有沒有繼續跑 |
|---|---|---|
| copy | 84 ms | 有（計數器 54 → 69） |
| `--ondemand`（userfaultfd，daemon 按需供應頁面） | 35 ms | 有（計數器 52 → 66） |

- **offload 在同一台機器上不會比較快**：要保留來源 VM 繼續跑，就得等 daemon 把記憶體存好才能 resume，否則存下來的記憶體會被 guest 改掉。guest 停的時間跟直接寫檔差不多。
  它的價值在於 snapshot 的去處可以自己決定（加密、壓縮、直接送到物件儲存），而不是速度。
- **真正讓 snapshot 變快的是 `shared=on` 帶來的稀疏寫入**：guest 只碰過 95M，就只寫 95M。
  mini-vmm 之後也改成這樣：寫 `mem.bin` 時跳過全零的頁面，留成檔案空洞（guest 沒碰過的匿名記憶體讀起來是共用的零頁，檢查很便宜）。
  1 GiB、2 vCPU 的 guest，各跑兩次：

  | mini-vmm 寫記憶體 | 寫到 ext4 | 寫到 tmpfs | 實際寫出 |
  |---|---|---|---|
  | 改之前（整份寫出） | 1288～1337 ms | 891 ms（另一次 8763 ms，當時記憶體吃緊） | 1.0 G |
  | 改之後（跳過零頁） | 240～331 ms | 223～236 ms | 94～96 M |

  上面「snapshot / restore 時間」表格裡 mini-vmm 的數字是改之前量的。
- 還原時 `--ondemand` 跟前面的 `memory_restore_mode=ondemand` 一樣，固定幾十毫秒，跟記憶體大小無關。

## delta snapshot（PR #9115，2026-12-07 合併進 main）

上游 issue [#8645](https://github.com/cloud-hypervisor/cloud-hypervisor/issues/8645) 在討論「只存改過的記憶體」的 snapshot，
[PR #9115](https://github.com/cloud-hypervisor/cloud-hypervisor/pull/9115) 先做了一種：VM 用 `memory_restore_mode=copyonwrite` 從某份 snapshot（以下叫 base）還原後，
`snapshot --mode delta` 只寫出還原後被 guest 改過的頁面，存成 `memory-ranges-delta`。
它怎麼知道哪些頁被改過：copy-on-write 還原是把 base 的記憶體檔 `MAP_PRIVATE` 映射進來，guest 一寫，該頁就變成私有的複本；
PR 讀 `/proc/self/pagemap`，把「不再指向檔案」的頁面挑出來。所以不需要 KVM dirty log，也不用事先開追蹤。
還原時把 base 的 `memory-ranges` 連結進 delta 的目錄，CH 先映射 base，再把 delta 的頁面蓋上去。
這個 PR 在 2026-12-07 合併進 main（merge commit `2fd5890`），當時最新的正式版是 v55.0，所以要等 v55.0 之後的版本才會有。

測法（`tools/cloud-hypervisor/delta-snapshot.sh`，PR 的 commit `185e0f2`，512 MiB、2 vCPU，寫到 tmpfs）：
從 base 還原，在 guest 的 tmpfs 裡用 `dd` 寫 N MiB 亂數（等於弄髒 N MiB 記憶體），然後同一台 VM 先做 delta、再做 full snapshot，比較 guest 停多久。
最後用 base + delta 還原，檢查 guest 裡那個檔案的 md5 跟 snapshot 前一樣，背景計數器也還在往上跳。三輪：

| guest 弄髒 | delta：guest 停 | delta 檔大小 | full：guest 停 | full 記憶體檔 | 從 base + delta 還原到 `Running` | md5 一致、guest 繼續跑 |
|---|---|---|---|---|---|---|
| 0 MiB | 14～16 ms | 3.1～3.2M | 316～791 ms | 512M | 27～30 ms | 三輪都是 |
| 16 MiB | 21～59 ms | 21M | 320～2099 ms | 512M | 34～48 ms | 三輪都是 |
| 64 MiB | 42～79 ms | 70～71M | 306～848 ms | 512M | 66～111 ms | 三輪都是 |

合併前作者 rebase 過一次（commit `24ec47f`，各 commit 內容沒變）。用 rebase 後的版本再跑一輪：delta 停 18／31／76 ms、檔案 3.2M／21M／70M、還原 37～73 ms、md5 都一致，跟上表一樣；
full snapshot 那輪是 1162～3636 ms，又是 tmpfs 寫入慢的時候。

- guest 停的時間跟改過多少記憶體成正比，跟 VM 有多大無關。full snapshot 要把 512M 整份寫出（copy-on-write 還原出來的記憶體不是 `shared=on`，沒有前面那種稀疏寫入），時間又受 tmpfs 寫入速度影響，起伏很大。
- 什麼都沒做也有 3M：guest kernel 和背景的計數器迴圈本身就會改到一些頁面。
- **delta 是相對 base 的累積差異，不是相對上一份 delta**：從 delta1（弄髒 32 MiB，檔案 38M）還原，什麼都不做馬上再做 delta2，delta2 一樣是 38M。
  因為還原時蓋上去的頁面本身就是私有複本。好處是還原永遠只要 base + 最新一份 delta；壞處是 delta 會越存越大，直到等於「從 base 以來改過的全部頁面」。
  這跟 mini-vmm 的 Remus（只送上一輪之後的 dirty page）不同，比較像「一個 base 配很多個分身」的用法。
- delta2 還原後 md5 一致；delta1 用 `memory_restore_mode=copy` 還原也正常。對 `copy` 還原出來的 VM 做 delta 會被拒絕（`The VM was not restored with memory_restore_mode=copyonwrite`），跟 PR 文件寫的一樣。
- 還原到 `Running` 的時間跟 delta 大小有關（要把 delta 讀進來蓋上去），base 本身照樣是按需載入。

## 怎麼重跑

需要自己編好 Cloud Hypervisor（`cargo build --release`，預設路徑 `~/src/cloud-hypervisor/target/release`，可用 `CH_DIR` 改），並先 `make all initramfs disk`。

```bash
tools/cloud-hypervisor/snapshot-restore.sh 4 256 4        # snapshot → kill → restore，檢查計數器和檔案 md5
KEEP=1 tools/cloud-hypervisor/snapshot-restore.sh 4 256 4 virtio_blk.num_request_queues=1   # guest 只用 1 個 queue，保留 snapshot
python3 tools/cloud-hypervisor/state-json.py /tmp/ch-snap-n4-m256/state.json        # 拆解 state.json
tools/cloud-hypervisor/timing.sh                          # 上面的時間表
tools/cloud-hypervisor/checkpoint-loop.sh 20              # 連續 snapshot
tools/cloud-hypervisor/offload.sh 256 5                   # offload daemon 和 file snapshot 比較
CH_DIR=~/src/ch-main/target/release tools/cloud-hypervisor/delta-snapshot.sh 512 "0 16 64"   # delta snapshot
```

delta snapshot 要用 2026-12-07 之後的 main 或 v55.0 之後的版本編，例如：`git fetch origin main && git worktree add ~/src/ch-main origin/main && cd ~/src/ch-main && cargo build --release`。

Cloud Hypervisor 的 serial 用 `--serial tty` 時不會讀 pipe 進來的輸入，所以腳本改用 `--serial socket=`，再用 `serial-console.py` 接上去打字。
