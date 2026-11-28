#!/bin/bash
# Cloud Hypervisor pause -> snapshot -> kill -> restore -> resume.
# usage: ch-snap.sh <vcpus> [mem MiB] [num_queues] [extra cmdline] [restore mode]
set -u
N=${1:-4}; MEM=${2:-256}; NQ=${3:-$N}; EXTRA=${4:-}; RMODE=${5:-copy}
S=$(dirname "$0")
CH=${CH_DIR:-$HOME/src/cloud-hypervisor/target/release}
REPO=$(cd "$S/../.." && pwd)
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
# The guest kernel has no kvmclock; give it the TSC frequency (see docs/vmm-comparison.md).
TSC_KHZ=${TSC_KHZ:-$(awk '/^cpu MHz/ {printf "%d", $4 * 1000; exit}' /proc/cpuinfo)}
WORK=/tmp/ch-work; SNAP=/tmp/ch-snap-n$N-m$MEM
SOCK=$WORK/api.sock; SER=$WORK/serial.sock
mkdir -p $WORK; rm -rf $SNAP; mkdir -p $SNAP
cp -f $REPO/build/initramfs.cpio.gz $WORK/initramfs.cpio.gz
[ -f $WORK/disk.img ] || { truncate -s 64M $WORK/disk.img; mkfs.ext4 -q -F $WORK/disk.img; }
CMDLINE="console=ttyS0 reboot=k panic=1 i8042.noaux i8042.nomux i8042.nopnp tsc_early_khz=$TSC_KHZ $EXTRA"
ms() { echo $(( $(date +%s%N) / 1000000 )); }

rm -f $SOCK $SER $WORK/boot.out $WORK/restore.out
$CH/cloud-hypervisor --api-socket $SOCK --cpus boot=$N --memory size=${MEM}M \
  --kernel "$KERNEL" --initramfs $WORK/initramfs.cpio.gz --cmdline "$CMDLINE" \
  --serial socket=$SER --console off --disk path=$WORK/disk.img,image_type=raw,num_queues=$NQ \
  > $WORK/ch-boot.log 2>&1 &
CHPID=$!
python3 $S/serial-console.py $SER $WORK/boot.out @4 'mount -t ext4 /dev/vda /mnt' \
  '(for q in 1 2 3 4 5 6 7 8; do dd if=/dev/urandom of=/mnt/f$q bs=64k count=4 2>/dev/null & done; wait); sync' \
  'md5sum /mnt/f1 | sed "s/^/MD5=/"' \
  'dmesg | grep -i "virtio_blk.*queues"' \
  '(i=0; while true; do i=$((i+1)); echo $i > /tmp/counter; sleep 1; done) &' @4 &
CON=$!
sleep 9
t0=$(ms); $CH/ch-remote --api-socket=$SOCK pause; t1=$(ms)
$CH/ch-remote --api-socket=$SOCK snapshot file://$SNAP; t2=$(ms)
kill -9 $CHPID; wait $CHPID 2>/dev/null; wait $CON 2>/dev/null
echo "STAT ch op=save vcpus=$N mem_mib=$MEM pause_ms=$((t1-t0)) snapshot_ms=$((t2-t1)) state_json=$(stat -c %s $SNAP/state.json)"
tr -d '\r' < $WORK/boot.out | grep -aE 'MD5=|default/read/poll' | head -3

rm -f $SOCK $SER
t3=$(ms)
$CH/cloud-hypervisor --api-socket $SOCK \
  --restore source_url=file://$SNAP,resume=true,memory_restore_mode=$RMODE,serial_socket=$SER \
  > $WORK/ch-restore.log 2>&1 &
RPID=$!
# Time until the API reports the VM running.
for i in $(seq 200); do
  st=$($CH/ch-remote --api-socket=$SOCK info 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])' 2>/dev/null)
  [ "$st" = "Running" ] && break; sleep 0.02
done
t4=$(ms)
echo "STAT ch op=restore mode=$RMODE restore_to_running_ms=$((t4-t3)) state=$st"
python3 $S/serial-console.py $SER $WORK/restore.out @1 'cat /tmp/counter' 'sleep 2; cat /tmp/counter' \
  'md5sum /mnt/f1 | sed "s/^/MD5=/"' \
  'echo again > /mnt/after; sync; echo 3 > /proc/sys/vm/drop_caches; cat /mnt/after' 'nproc' @3
kill -9 $RPID 2>/dev/null; wait $RPID 2>/dev/null
tr -d '\r' < $WORK/restore.out | grep -aE '^[0-9]+$|MD5=|^again' | head -6
[ -n "${KEEP:-}" ] || rm -rf $SNAP   # KEEP=1 keeps the snapshot for state-json.py
