#!/bin/bash
# Mini Remus failover test.
#
# Starts a backup, boots a primary that checkpoints to it every INTERVAL ms, runs a
# counter in the guest that prints SEQ<n> to the console, kills the primary with
# SIGKILL, and lets the backup take over. Because console output is only released
# after its checkpoint is committed, the SEQ numbers seen across primary + backup
# should continue without duplicates.
#
# usage: tools/m6-failover.sh [interval_ms] [vcpus] [seconds before kill]
set -u
cd "$(dirname "$0")/.."

INTERVAL=${1:-50}
VCPUS=${2:-1}
RUN_SECS=${3:-12}
KERNEL=${KERNEL:-"/mnt/c/Program Files/WSL/tools/kernel"}
SOCK=/tmp/mini-vmm-remus.sock
DIR=/tmp/mini-vmm-remus
OUT=build/m6
mkdir -p "$OUT"
rm -rf "$DIR"

make -s all initramfs || exit 1

# Backup: its stdin only speaks after the takeover.
( sleep $((RUN_SECS + 8)); printf 'echo BACKUP_SHELL_OK\n'; sleep 2; printf 'reboot -f\n'; sleep 2 ) | \
  timeout $((RUN_SECS + 25)) ./build/mini-vmm backup "$SOCK" "$DIR" > "$OUT/backup.out" 2>&1 &
BACKUP=$!
sleep 1

( sleep 5; printf '%s\n' '(i=0; while true; do i=$((i+1)); echo SEQ$i; sleep 0.2; done) &'; sleep 60 ) | \
  ./build/mini-vmm linux -k "$KERNEL" -i build/initramfs.cpio.gz -n "$VCPUS" -m 256 \
    -R "$SOCK" -I "$INTERVAL" > "$OUT/primary.out" 2>&1 &
PRIMARY=$!

sleep "$RUN_SECS"
kill -9 "$PRIMARY"
echo "primary killed after ${RUN_SECS}s"
wait "$BACKUP"
echo "backup exit=$?"

tr -d '\r' < "$OUT/primary.out" > "$OUT/primary.txt"
tr -d '\r' < "$OUT/backup.out" > "$OUT/backup.txt"

grep -E '^RSTAT|remus:' "$OUT/primary.txt" | tail -4
grep -E 'primary lost|restored|BACKUP_SHELL_OK$' "$OUT/backup.txt"

p_last=$(grep -oE 'SEQ[0-9]+' "$OUT/primary.txt" | tail -1 | tr -d SEQ)
b_first=$(grep -oE 'SEQ[0-9]+' "$OUT/backup.txt" | head -1 | tr -d SEQ)
b_last=$(grep -oE 'SEQ[0-9]+' "$OUT/backup.txt" | tail -1 | tr -d SEQ)
echo "primary printed up to SEQ$p_last, backup continued with SEQ$b_first .. SEQ$b_last"

all=$(cat "$OUT/primary.txt" "$OUT/backup.txt" | grep -oE 'SEQ[0-9]+' | tr -d SEQ)
dups=$(sort -n <<<"$all" | uniq -d | wc -l)
gaps=$(awk 'NR>1 && $1 != prev+1 {g++} {prev=$1} END {print g+0}' <<<"$all")
echo "duplicates=$dups gaps=$gaps"
