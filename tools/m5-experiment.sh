#!/bin/bash
# Snapshot experiment: virtqueue state size and (de)serialization time for v0 / v1 / v2,
# with the number of enabled queues driven by the vCPU count.
#
# For every (vCPUs, format): boot, write a file to /dev/vda, snapshot (Ctrl-A s),
# restore in a new process, check the file's md5 and write again, then reboot.
#
# usage: tools/m5-experiment.sh [vcpu list] [format list] [extra boot args]
#   e.g. tools/m5-experiment.sh "1 2 4 8" "v0 v1 v2" -E
set -u
cd "$(dirname "$0")/.."

VCPUS=${1:-"1 2 4 8"}
FORMATS=${2:-"v0 v1 v2"}
shift $(( $# > 2 ? 2 : $# ))
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
SNAPROOT=${SNAPROOT:-/tmp/mini-vmm-exp}
OUT=${OUT:-build/m5-results.md}

LOGDIR=${LOGDIR:-build/m5-logs}

make -s all initramfs disk || exit 1
mkdir -p "$SNAPROOT" "$LOGDIR"

field() { sed -n "s/.*[ ]$1=\([^ \r]*\).*/\1/p" <<<"$2" | head -1; }

{
echo "| vCPUs | queues (enabled/offered) | format | device state (bytes) | save (ns) | load (ns) | JSON (bytes) | JSON save (ns) | restore OK |"
echo "|---|---|---|---|---|---|---|---|---|"
} > "$OUT"

for n in $VCPUS; do
  for f in $FORMATS; do
    snap="$SNAPROOT/n$n-$f"
    rm -rf "$snap"
    blog="$LOGDIR/n$n-$f.boot.log"
    : > "$blog"
    # Snapshot only once the guest has printed the md5, not after a fixed delay.
    ( sleep 5; printf '%s\n' \
        'mount -t ext4 /dev/vda /mnt' \
        '(for q in 1 2 3 4 5 6 7 8; do dd if=/dev/urandom of=/mnt/f$q bs=64k count=4 2>/dev/null & done; wait); sync' \
        'md5sum /mnt/f1 | sed "s/^/MD5=/"'
      for i in $(seq 150); do grep -aq '^MD5=' "$blog" && break; sleep 0.2; done
      sleep 0.5; printf '\001s'; sleep 15 ) | \
      timeout 60 ./build/mini-vmm linux -k "$KERNEL" -i build/initramfs.cpio.gz -n "$n" -m 256 \
        -d build/disk.img -S "$snap" -F "$f" "$@" 2>&1 | stdbuf -o0 tr -d '\r' > "$blog"
    boot=$(cat "$blog")
    save=$(grep '^STAT op=save' <<<"$boot")
    md5_before=$(grep -o '^MD5=[0-9a-f]*' <<<"$boot" | head -1)

    rest=$( ( sleep 2; printf '%s\n' \
        'md5sum /mnt/f1 | sed "s/^/MD5=/"' \
        'echo again > /mnt/after; sync; echo 3 > /proc/sys/vm/drop_caches; cat /mnt/after | sed "s/^/AFTER=/"' \
        'umount /mnt; reboot -f'; sleep 6 ) | \
      timeout 30 ./build/mini-vmm restore "$snap" 2>&1 | tr -d '\r')
    printf '%s\n' "$rest" > "$LOGDIR/n$n-$f.restore.log"
    load=$(grep '^STAT op=restore' <<<"$rest")
    md5_after=$(grep -o '^MD5=[0-9a-f]*' <<<"$rest" | head -1)
    ok=no
    if [ -n "$md5_before" ] && [ "$md5_before" = "$md5_after" ] && grep -q '^AFTER=again' <<<"$rest"; then
      ok=yes
    fi
    grep -E 'avail_event|cannot|not restorable' <<<"$boot$rest" >&2

    echo "| $n | $(field queues "$save") | $f | $(field dev_bytes "$save") | $(field dev_ns "$save") | $(field dev_ns "$load") | $(field json_bytes "$save") | $(field json_ns "$save") | $ok |" | tee -a "$OUT"
  done
done
echo "results: $OUT"
