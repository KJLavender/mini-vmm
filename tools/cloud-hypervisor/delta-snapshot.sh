#!/bin/bash
# Test Cloud Hypervisor delta snapshots (`snapshot --mode delta`, PR #9115, merged after v55.0).
#
# 1. boot, take a full "base" snapshot
# 2. for each N: restore base with memory_restore_mode=copyonwrite, dirty N MiB of
#    guest RAM (a file in the guest's tmpfs), then take a delta and a full snapshot
#    and compare how long the guest is paused and how much is written
# 3. link base/memory-ranges into the delta, restore it, and check the guest file's
#    md5 and that the guest keeps running
#
# usage: CH_DIR=~/src/ch-main/target/release tools/cloud-hypervisor/delta-snapshot.sh [mem MiB] [N list]
set -u
S=$(cd "$(dirname "$0")" && pwd)
CH=${CH_DIR:-$HOME/src/cloud-hypervisor/target/release}
REPO=$(cd "$S/../.." && pwd)
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
# The guest kernel has no kvmclock; give it the TSC frequency (see docs/vmm-comparison.md).
TSC_KHZ=${TSC_KHZ:-$(awk '/^cpu MHz/ {printf "%d", $4 * 1000; exit}' /proc/cpuinfo)}
MEM=${1:-512}; SIZES=${2:-"0 16 64"}; N=2
W=/tmp/ch-delta
rm -rf $W; mkdir -p $W
cp -f $REPO/build/initramfs.cpio.gz $W/initramfs.cpio.gz
truncate -s 64M $W/disk.img; mkfs.ext4 -q -F $W/disk.img
API=$W/api.sock; SER=$W/serial.sock
ms() { echo $(( $(date +%s%N) / 1000000 )); }
vmstate() { $CH/ch-remote --api-socket=$API info 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])' 2>/dev/null; }
wait_running() { for i in $(seq 1000); do [ "$(vmstate)" = "Running" ] && return 0; sleep 0.01; done; return 1; }
console() { python3 $S/serial-console.py $SER "$@" > /dev/null 2>&1; }
paused_snapshot() {  # $1 = target dir, $2.. = extra ch-remote snapshot args; prints ms paused
  mkdir -p $1
  local t0=$(ms)
  $CH/ch-remote --api-socket=$API pause
  $CH/ch-remote --api-socket=$API snapshot "${@:2}" file://$1 || echo "snapshot failed" >&2
  $CH/ch-remote --api-socket=$API resume
  echo $(( $(ms) - t0 ))
}

# 1. base
rm -f $API $SER
$CH/cloud-hypervisor --api-socket $API --cpus boot=$N --memory size=${MEM}M \
  --kernel "$KERNEL" --initramfs $W/initramfs.cpio.gz --cmdline "console=ttyS0 panic=1 tsc_early_khz=$TSC_KHZ" \
  --serial socket=$SER --console off --disk path=$W/disk.img,image_type=raw,num_queues=$N > $W/base.log 2>&1 &
P=$!
console $W/base.out @4 '(i=0; while true; do i=$((i+1)); echo $i > /tmp/counter; sleep 0.1; done) &' @1
paused_snapshot $W/base > /dev/null
kill -9 $P; wait $P 2>/dev/null
echo "base snapshot: memory-ranges $(du -h --apparent-size $W/base/memory-ranges | cut -f1)"

echo "| dirtied in guest (MiB) | delta: guest paused (ms) | delta file | full: guest paused (ms) | full memory file (on disk) | restore from delta | md5 match | guest running after restore |"
echo "|---|---|---|---|---|---|---|---|"
for n in $SIZES; do
  # 2. restore base copy-on-write, dirty n MiB, delta + full snapshot
  rm -f $API $SER
  $CH/cloud-hypervisor --api-socket $API \
    --restore source_url=file://$W/base,resume=true,memory_restore_mode=copyonwrite,serial_socket=$SER \
    > $W/r$n.log 2>&1 &
  P=$!
  wait_running || { echo "| $n | restore from base failed |"; kill -9 $P; continue; }
  rm -f $W/r$n.out
  console $W/r$n.out @0.5 \
    "dd if=/dev/urandom of=/tmp/blob bs=1M count=$n 2>/dev/null; md5sum /tmp/blob | sed 's/^/MD5=/'" @$((2 + n / 16))
  md5_before=$(tr -d '\r' < $W/r$n.out | grep -aoE '^MD5=[0-9a-f]+' | head -1)
  d_ms=$(paused_snapshot $W/delta-$n --mode delta)
  d_size=$(ls $W/delta-$n | grep -i delta | head -1)
  d_size=$( [ -n "$d_size" ] && du -h --apparent-size $W/delta-$n/$d_size | cut -f1 || echo "none")
  f_ms=$(paused_snapshot $W/full-$n)
  f_size=$(du -h $W/full-$n/memory-ranges | cut -f1)
  kill -9 $P; wait $P 2>/dev/null
  rm -rf $W/full-$n

  # 3. restore from base + delta
  ln -f $W/base/memory-ranges $W/delta-$n/memory-ranges
  rm -f $API $SER
  t0=$(ms)
  $CH/cloud-hypervisor --api-socket $API \
    --restore source_url=file://$W/delta-$n,resume=true,memory_restore_mode=copyonwrite,serial_socket=$SER \
    > $W/d$n.log 2>&1 &
  P=$!
  if wait_running; then r="$(( $(ms) - t0 )) ms"; else r="failed: $(grep -a -m1 -i error $W/d$n.log | cut -c1-80)"; fi
  rm -f $W/d$n.out
  console $W/d$n.out @0.5 "md5sum /tmp/blob | sed 's/^/MD5=/'" 'cat /tmp/counter' @1.5 'cat /tmp/counter' @1
  md5_after=$(tr -d '\r' < $W/d$n.out | grep -aoE '^MD5=[0-9a-f]+' | head -1)
  counters=$(tr -d '\r' < $W/d$n.out | grep -aE '^[0-9]+$' | tr '\n' ' ')
  match=no; [ -n "$md5_before" ] && [ "$md5_before" = "$md5_after" ] && match=yes
  kill -9 $P; wait $P 2>/dev/null
  echo "| $n | $d_ms | $d_size | $f_ms | $f_size | $r | $match | counter $counters|"
  rm -rf $W/delta-$n
done

# 4. chains: delta1 (32 MiB dirtied) -> restore delta1 copy-on-write -> delta2 right away
#    (how big is it?) -> restore delta2; and restore delta1 with memory_restore_mode=copy
restore() {  # $1 = snapshot dir, $2 = restore mode, $3 = log; returns 0 when running
  rm -f $API $SER
  $CH/cloud-hypervisor --api-socket $API \
    --restore source_url=file://$1,resume=true,memory_restore_mode=$2,serial_socket=$SER > $3 2>&1 &
  P=$!
  wait_running
}
md5_of() { rm -f $1; console $1 @0.5 "md5sum /tmp/blob | sed 's/^/MD5=/'" @1; tr -d '\r' < $1 | grep -aoE '^MD5=[0-9a-f]+' | head -1; }
echo
restore $W/base copyonwrite $W/c0.log || echo "chain: restore base failed"
rm -f $W/c0.out
console $W/c0.out @0.5 "dd if=/dev/urandom of=/tmp/blob bs=1M count=32 2>/dev/null; md5sum /tmp/blob | sed 's/^/MD5=/'" @4
m0=$(tr -d '\r' < $W/c0.out | grep -aoE '^MD5=[0-9a-f]+' | head -1)
paused_snapshot $W/d1 --mode delta > /dev/null
kill -9 $P; wait $P 2>/dev/null
ln -f $W/base/memory-ranges $W/d1/memory-ranges
echo "delta1 (32 MiB dirtied after a restore from base): $(du -h --apparent-size $W/d1/memory-ranges-delta | cut -f1)"

if restore $W/d1 copyonwrite $W/c1.log; then
  d2_ms=$(paused_snapshot $W/d2 --mode delta 2>$W/d2.err)
  kill -9 $P; wait $P 2>/dev/null
  if [ -f $W/d2/memory-ranges-delta ]; then
    echo "delta2 (taken right after restoring delta1, nothing new dirtied): $(du -h --apparent-size $W/d2/memory-ranges-delta | cut -f1), guest paused $d2_ms ms"
    ln -f $W/base/memory-ranges $W/d2/memory-ranges
    if restore $W/d2 copyonwrite $W/c2.log; then
      m2=$(md5_of $W/c2.out); echo "restore delta2: running, md5 match $([ "$m0" = "$m2" ] && echo yes || echo no)"
    else echo "restore delta2: failed: $(grep -a -m1 -i error $W/c2.log | cut -c1-120)"; fi
    kill -9 $P; wait $P 2>/dev/null
  else
    echo "delta2 failed: $(cut -c1-160 $W/d2.err | head -3)"
  fi
else echo "restore delta1 copyonwrite failed: $(grep -a -m1 -i error $W/c1.log | cut -c1-120)"; fi

if restore $W/d1 copy $W/c3.log; then
  m3=$(md5_of $W/c3.out); echo "restore delta1 with memory_restore_mode=copy: running, md5 match $([ "$m0" = "$m3" ] && echo yes || echo no)"
  rm -rf $W/d3; err=$( { paused_snapshot $W/d3 --mode delta > /dev/null; } 2>&1 | head -2 | cut -c1-160)
  echo "delta of a VM restored with copy: ${err:-succeeded (unexpected)}"
else echo "restore delta1 copy failed: $(grep -a -m1 -i error $W/c3.log | cut -c1-120)"; fi
kill -9 $P; wait $P 2>/dev/null
[ -n "${KEEP:-}" ] || rm -rf $W
