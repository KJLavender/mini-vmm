#!/bin/bash
# back-to-back full snapshots (pause -> snapshot -> resume), 256 MiB, tmpfs target.
set -u
S=$(dirname "$0")
CH=${CH_DIR:-$HOME/src/cloud-hypervisor/target/release}
REPO=$(cd "$S/../.." && pwd)
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
# The guest kernel has no kvmclock; give it the TSC frequency (see docs/vmm-comparison.md).
TSC_KHZ=${TSC_KHZ:-$(awk '/^cpu MHz/ {printf "%d", $4 * 1000; exit}' /proc/cpuinfo)}
WORK=/tmp/ch-work; N=2; MEM=256; ITER=${1:-20}
mkdir -p $WORK; cp -f $REPO/build/initramfs.cpio.gz $WORK/initramfs.cpio.gz
[ -f $WORK/disk.img ] || { truncate -s 64M $WORK/disk.img; mkfs.ext4 -q -F $WORK/disk.img; }
ms() { echo $(( $(date +%s%N) / 1000000 )); }

rm -f $WORK/api.sock $WORK/serial.sock
$CH/cloud-hypervisor --api-socket $WORK/api.sock --cpus boot=$N --memory size=${MEM}M \
  --kernel "$KERNEL" --initramfs $WORK/initramfs.cpio.gz --cmdline "console=ttyS0 panic=1 tsc_early_khz=$TSC_KHZ" \
  --serial socket=$WORK/serial.sock --console off --disk path=$WORK/disk.img,image_type=raw,num_queues=$N \
  > $WORK/p4.log 2>&1 &
P=$!
python3 $S/serial-console.py $WORK/serial.sock $WORK/p4.out @5 \
  '(i=0; while true; do i=$((i+1)); echo $i > /tmp/counter; sleep 0.1; done) &' @$((ITER / 2 + 25)) 'cat /tmp/counter' @2 &
C=$!
sleep 7
c0=$(ms)
paused=(); total=()
for i in $(seq $ITER); do
  d=/tmp/ch-p4; rm -rf $d; mkdir -p $d
  t0=$(ms)
  $CH/ch-remote --api-socket=$WORK/api.sock pause
  $CH/ch-remote --api-socket=$WORK/api.sock snapshot file://$d
  $CH/ch-remote --api-socket=$WORK/api.sock resume
  t1=$(ms)
  paused+=($((t1-t0)))
done
c1=$(ms)
wait $C; kill -9 $P; wait $P 2>/dev/null
rm -rf /tmp/ch-p4
python3 - "${paused[@]}" <<'EOF'
import sys, statistics as s
v = [int(x) for x in sys.argv[1:]]
print(f"CH full snapshot loop: n={len(v)} paused_ms avg={s.mean(v):.0f} min={min(v)} max={max(v)}")
EOF
echo "CH guest counter after loop: $(tr -d '\r' < $WORK/p4.out | grep -aE '^[0-9]+$' | tail -1) (0.1 s ticks)"

# mini-vmm: Ctrl-A c = snapshot and continue, same RAM/vCPUs, also to tmpfs.
MS=/tmp/mvmm-p4; rm -rf $MS
seq_keys=""
out=$( ( sleep 6; for i in $(seq 10); do printf '\001c'; sleep 1.5; done; printf 'reboot -f\n'; sleep 2 ) | \
  timeout 60 $REPO/build/mini-vmm linux -k "$KERNEL" -i $REPO/build/initramfs.cpio.gz -n $N -m $MEM \
    -d $REPO/build/disk.img -S $MS -F v1 2>&1 | tr -d '\r' | grep '^STAT op=save')
rm -rf $MS
python3 - <<EOF
import re, statistics as s
v = [float(x) for x in re.findall(r"total_ms=([0-9.]+)", """$out""")]
print(f"mini-vmm full snapshot (Ctrl-A c): n={len(v)} paused_ms avg={s.mean(v):.0f} min={min(v):.0f} max={max(v):.0f}")
EOF
