#!/bin/bash
# Cloud Hypervisor offload snapshot/restore (v53+) compared with a plain file snapshot.
# Guest RAM uses shared=on, which the offload path requires.
#
# A: pause -> snapshot file:// -> resume
# B: pause -> send-migration to offload_daemon (memfds, preserve_source=on)
#    -> wait for "migration-finished" -> resume
# C: restore from the daemon's snapshot, copy and --ondemand, then check the guest runs
#
# usage: tools/cloud-hypervisor/offload.sh [mem MiB] [rounds]
set -u
S=$(cd "$(dirname "$0")" && pwd)
CH=${CH_DIR:-$HOME/src/cloud-hypervisor/target/release}
REPO=$(cd "$S/../.." && pwd)
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
# The guest kernel has no kvmclock; give it the TSC frequency (see docs/vmm-comparison.md).
TSC_KHZ=${TSC_KHZ:-$(awk '/^cpu MHz/ {printf "%d", $4 * 1000; exit}' /proc/cpuinfo)}
MEM=${1:-256}; ROUNDS=${2:-5}; N=2
WORK=/tmp/ch-offload
rm -rf $WORK; mkdir -p $WORK
cp -f $REPO/build/initramfs.cpio.gz $WORK/initramfs.cpio.gz
truncate -s 64M $WORK/disk.img; mkfs.ext4 -q -F $WORK/disk.img
API=$WORK/api.sock; SER=$WORK/serial.sock; EV=$WORK/events.json
ms() { echo $(( $(date +%s%N) / 1000000 )); }
stats() { python3 -c 'import sys,statistics as s; v=[int(x) for x in sys.argv[1:]]; print(f"avg={s.mean(v):.0f} min={min(v)} max={max(v)} n={len(v)}")' "$@"; }
vmstate() { $CH/ch-remote --api-socket=$API info 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])' 2>/dev/null; }
wait_running() { for i in $(seq 1000); do [ "$(vmstate)" = "Running" ] && return 0; sleep 0.01; done; return 1; }

rm -f $API $SER $EV
$CH/cloud-hypervisor --api-socket $API --event-monitor path=$EV --cpus boot=$N \
  --memory size=${MEM}M,shared=on \
  --kernel "$KERNEL" --initramfs $WORK/initramfs.cpio.gz \
  --cmdline "console=ttyS0 panic=1 tsc_early_khz=$TSC_KHZ" \
  --serial socket=$SER --console off --disk path=$WORK/disk.img,image_type=raw,num_queues=$N \
  > $WORK/ch.log 2>&1 &
P=$!
python3 $S/serial-console.py $SER $WORK/boot.out @4 \
  '(i=0; while true; do i=$((i+1)); echo $i > /tmp/counter; sleep 0.1; done) &' @1 > /dev/null 2>&1

# A: file snapshot
fileA=()
for r in $(seq $ROUNDS); do
  d=$WORK/file-$r; mkdir -p $d
  t0=$(ms)
  $CH/ch-remote --api-socket=$API pause
  $CH/ch-remote --api-socket=$API snapshot file://$d
  $CH/ch-remote --api-socket=$API resume
  fileA+=($(( $(ms) - t0 )))
  [ $r -lt $ROUNDS ] && rm -rf $d
done
echo "A file snapshot (shared=on), guest paused ms: $(stats "${fileA[@]}")"
echo "  memory-ranges apparent $(du -h --apparent-size $WORK/file-$ROUNDS/memory-ranges | cut -f1), on disk $(du -h $WORK/file-$ROUNDS/memory-ranges | cut -f1)"

# B: offload snapshot, source preserved
offB=(); dmnB=()
for r in $(seq $ROUNDS); do
  out=$WORK/offload-$r; rm -rf $out; mkdir -p $out; rm -f $WORK/offload.sock
  $CH/offload_daemon snapshot --socket $WORK/offload.sock --output-dir $out > $WORK/daemon-$r.log 2>&1 &
  D=$!
  for i in $(seq 200); do [ -S $WORK/offload.sock ] && break; sleep 0.01; done
  before=$(grep -c 'migration-finished' $EV)
  t0=$(ms)
  $CH/ch-remote --api-socket=$API pause
  $CH/ch-remote --api-socket=$API send-migration \
    destination_url=unix:$WORK/offload.sock,memory_mode=memfds,preserve_source=on
  for i in $(seq 3000); do
    [ "$(grep -c 'migration-finished' $EV)" -gt "$before" ] && break
    grep -q 'migration-failed' $EV && { echo "migration failed"; break; }
    sleep 0.005
  done
  t1=$(ms)
  $CH/ch-remote --api-socket=$API resume
  t2=$(ms)
  wait $D; t3=$(ms)
  offB+=($((t2 - t0))); dmnB+=($((t3 - t0)))
  [ $r -lt $ROUNDS ] && rm -rf $out
done
echo "B offload snapshot (memfds, preserve_source), guest paused ms: $(stats "${offB[@]}")"
echo "  daemon finished writing after ms: $(stats "${dmnB[@]}")"
ls -la $WORK/offload-$ROUNDS | tail -n +2
kill -9 $P; wait $P 2>/dev/null

# C: restore from the daemon's snapshot
for mode in copy ondemand; do
  rm -f $API $SER $WORK/restore.sock
  $CH/cloud-hypervisor --api-socket $API > $WORK/restore-$mode.log 2>&1 &
  R=$!
  for i in $(seq 200); do [ -S $API ] && break; sleep 0.01; done
  t0=$(ms)
  $CH/ch-remote --api-socket=$API receive-migration receiver_url=unix:$WORK/restore.sock &
  for i in $(seq 200); do [ -S $WORK/restore.sock ] && break; sleep 0.01; done
  extra=""; [ $mode = ondemand ] && extra="--ondemand"
  $CH/offload_daemon restore --socket $WORK/restore.sock --input-dir $WORK/offload-$ROUNDS --resume $extra \
    > $WORK/daemon-restore-$mode.log 2>&1 &
  DR=$!
  if wait_running; then t1=$(ms); res="$((t1 - t0)) ms"; else res="did not reach Running"; fi
  rm -f $WORK/restore-$mode.out
  python3 $S/serial-console.py $SER $WORK/restore-$mode.out @0.5 'cat /tmp/counter' @1.5 'cat /tmp/counter' @1 > /dev/null 2>&1
  counter=$(tr -d '\r' < $WORK/restore-$mode.out | grep -aE '^[0-9]+$' | tr '\n' ' ')
  echo "C restore via daemon ($mode): to Running $res; guest counter after restore: $counter"
  kill -9 $R $DR 2>/dev/null; wait $R $DR 2>/dev/null
done
[ -n "${KEEP:-}" ] || rm -rf $WORK
