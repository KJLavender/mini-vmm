#!/bin/bash
# snapshot/restore time vs guest memory, Cloud Hypervisor and mini-vmm side by side.
set -u
S=$(dirname "$0")
CH=${CH_DIR:-$HOME/src/cloud-hypervisor/target/release}
REPO=$(cd "$S/../.." && pwd)
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
# The guest kernel has no kvmclock; give it the TSC frequency (see docs/vmm-comparison.md).
TSC_KHZ=${TSC_KHZ:-$(awk '/^cpu MHz/ {printf "%d", $4 * 1000; exit}' /proc/cpuinfo)}
WORK=/tmp/ch-work
mkdir -p $WORK; cp -f $REPO/build/initramfs.cpio.gz $WORK/initramfs.cpio.gz
[ -f $WORK/disk.img ] || { truncate -s 64M $WORK/disk.img; mkfs.ext4 -q -F $WORK/disk.img; }
N=2
ms() { echo $(( $(date +%s%N) / 1000000 )); }
evt() { grep -a "event = $1" $2 | head -1 | sed -E 's/.* ([0-9.]+)s:.*/\1/'; }

echo "| VMM | RAM (MiB) | snapshot total (ms) | state + serialize (ms) | write files (ms) | vmstate/state.json (bytes) | restore copy (ms) | restore ondemand (ms) | restore copyonwrite (ms) |"
echo "|---|---|---|---|---|---|---|---|---|"
for MEM in 256 1024 2048; do
  # ---- Cloud Hypervisor ----
  SNAP=$HOME/snaps/ch-p3-$MEM; rm -rf $SNAP; mkdir -p $SNAP
  rm -f $WORK/api.sock $WORK/serial.sock $WORK/p3.log
  $CH/cloud-hypervisor -v --log-file $WORK/p3.log --api-socket $WORK/api.sock --cpus boot=$N --memory size=${MEM}M \
    --kernel "$KERNEL" --initramfs $WORK/initramfs.cpio.gz --cmdline "console=ttyS0 panic=1 tsc_early_khz=$TSC_KHZ" \
    --serial socket=$WORK/serial.sock --console off --disk path=$WORK/disk.img,image_type=raw,num_queues=$N &
  P=$!
  python3 $S/serial-console.py $WORK/serial.sock /dev/null @6 >/dev/null 2>&1   # attach console so the guest is not blocked
  $CH/ch-remote --api-socket=$WORK/api.sock pause
  t0=$(ms); $CH/ch-remote --api-socket=$WORK/api.sock snapshot file://$SNAP; t1=$(ms)
  kill -9 $P; wait $P 2>/dev/null
  a=$(evt snapshotting $WORK/p3.log); b=$(evt snapshotted $WORK/p3.log)
  st_ms=$(python3 -c "print(f'{($b-$a)*1000:.2f}')")
  tot=$((t1-t0)); wr=$(python3 -c "print(f'{$tot-$st_ms:.1f}')")
  restores=""
  for mode in copy ondemand copyonwrite; do
    rm -f $WORK/api.sock $WORK/serial.sock
    t3=$(ms)
    $CH/cloud-hypervisor --api-socket $WORK/api.sock \
      --restore source_url=file://$SNAP,resume=true,memory_restore_mode=$mode,serial_socket=$WORK/serial.sock \
      > $WORK/p3-restore.log 2>&1 &
    R=$!
    st=""
    for i in $(seq 500); do
      st=$($CH/ch-remote --api-socket=$WORK/api.sock info 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])' 2>/dev/null)
      [ "$st" = "Running" ] && break; sleep 0.01
    done
    t4=$(ms)
    kill -9 $R; wait $R 2>/dev/null
    [ "$st" = "Running" ] && restores="$restores $((t4-t3)) |" || restores="$restores fail |"
  done
  echo "| Cloud Hypervisor | $MEM | $tot | $st_ms | $wr | $(stat -c %s $SNAP/state.json) |$restores"

  # ---- mini-vmm ----
  MS=$HOME/snaps/mvmm-p3-$MEM; rm -rf $MS
  out=$( ( sleep 6; printf '\001s'; sleep 20 ) | timeout 60 $REPO/build/mini-vmm linux -k "$KERNEL" \
      -i $REPO/build/initramfs.cpio.gz -n $N -m $MEM -d $REPO/build/disk.img -S $MS -F v1 2>&1 | tr -d '\r' | grep '^STAT')
  mem_ms=$(sed -E 's/.*mem_ms=([0-9.]+).*/\1/' <<<"$out"); tot_ms=$(sed -E 's/.*total_ms=([0-9.]+).*/\1/' <<<"$out")
  vmst=$(sed -E 's/.*vmstate_bytes=([0-9]+).*/\1/' <<<"$out")
  state_ms=$(python3 -c "print(f'{$tot_ms-$mem_ms:.2f}')")
  rout=$( ( sleep 2; printf '\001x' ) | timeout 20 $REPO/build/mini-vmm restore $MS 2>&1 | tr -d '\r' | grep '^STAT')
  r_ms=$(sed -E 's/.*total_ms=([0-9.]+).*/\1/' <<<"$rout")
  echo "| mini-vmm | $MEM | $tot_ms | $state_ms | $mem_ms | $vmst | – | – | $r_ms |"
  [ -z "$out" ] && echo "mini-vmm $MEM failed" >&2
  rm -rf $SNAP $MS
done
