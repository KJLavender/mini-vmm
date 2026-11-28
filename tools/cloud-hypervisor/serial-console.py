#!/usr/bin/env python3
"""Drive a Cloud Hypervisor serial socket.

usage: serial-console.py <socket> <output file> <step>...
A step is either "@<seconds>" (wait) or a line to type. Output is appended to the file
until the socket closes or the last step plus 3 s has passed.
"""
import socket
import sys
import threading
import time

sock_path, out_path, steps = sys.argv[1], sys.argv[2], sys.argv[3:]

s = None
for _ in range(100):
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(sock_path)
        break
    except OSError:
        s = None
        time.sleep(0.1)
if s is None:
    sys.exit(f"cannot connect to {sock_path}")

out = open(out_path, "ab")
done = threading.Event()


def reader():
    while not done.is_set():
        try:
            data = s.recv(4096)
        except OSError:
            break
        if not data:
            break
        out.write(data)
        out.flush()
    done.set()


t = threading.Thread(target=reader, daemon=True)
t.start()
for step in steps:
    if done.is_set():
        break
    if step.startswith("@"):
        time.sleep(float(step[1:]))
    else:
        s.sendall(step.encode() + b"\n")
done.wait(3)
done.set()
s.close()
