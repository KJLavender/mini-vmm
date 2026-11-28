#!/usr/bin/env python3
"""Break a Cloud Hypervisor state.json down by component.

Each Snapshot node is {"snapshots": {...children...}, "snapshot_data": {"state": "<json>"}}
(the leaf state is itself a JSON string, so it is escaped once more in the file).
"""
import json
import sys

path = sys.argv[1]
raw = open(path, "rb").read()
root = json.loads(raw)
rows = []


def walk(node, name):
    data = node.get("snapshot_data")
    if data and data.get("state"):
        inner = data["state"]
        escaped = len(json.dumps(inner))          # as it appears in state.json
        rows.append((name, len(inner), escaped, inner))
    for k, child in node.get("snapshots", {}).items():
        walk(child, f"{name}/{k}" if name else k)


walk(root, "")
print(f"state.json total {len(raw)} bytes, {len(rows)} leaf states")
print(f"{'component':55s} {'inner':>8s} {'in file':>8s}")
for name, inner, esc, _ in sorted(rows, key=lambda r: -r[2]):
    print(f"{name[:55]:55s} {inner:8d} {esc:8d}")

for name, inner, esc, s in rows:
    if "queues" in s and "desc_table" in s:
        st = json.loads(s)
        qs = st["queues"]
        ready = sum(1 for q in qs if q["ready"])
        one = len(json.dumps(qs[0], separators=(",", ":")))
        print(f"\n{name}: {len(qs)} queue entries, {ready} ready; one entry {one} bytes: {json.dumps(qs[0], separators=(',', ':'))}")
        print("other fields:", {k: (v if not isinstance(v, list) else f'list[{len(v)}]') for k, v in st.items() if k != 'queues'})
    if "acked_features" in s and "disk_path" in s:
        print(f"\n{name}: {s[:300]}")
