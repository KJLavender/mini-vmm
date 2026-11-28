#!/usr/bin/env python3
"""Build a gzip'd newc cpio initramfs with a static busybox and our /init.

Usage: mkinitramfs.py <static-busybox> <init-script> <output.cpio.gz>

Written by hand so we need neither the cpio tool nor root (for /dev/console).
"""
import gzip
import stat
import sys

S_DIR = stat.S_IFDIR | 0o755
S_EXE = stat.S_IFREG | 0o755
S_LNK = stat.S_IFLNK | 0o777
S_CHR = stat.S_IFCHR | 0o600


class Cpio:
    def __init__(self):
        self.buf = bytearray()
        self.ino = 1

    def _pad(self):
        while len(self.buf) % 4:
            self.buf.append(0)

    def add(self, name, mode, data=b"", rdev=(0, 0)):
        name_b = name.encode() + b"\0"
        fields = [self.ino, mode, 0, 0, 2 if stat.S_ISDIR(mode) else 1, 0,
                  len(data), 0, 0, rdev[0], rdev[1], len(name_b), 0]
        self.buf += b"070701" + b"".join(b"%08x" % f for f in fields)
        self.buf += name_b
        self._pad()
        self.buf += data
        self._pad()
        self.ino += 1

    def finish(self):
        self.add("TRAILER!!!", 0)
        return bytes(self.buf)


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    busybox, init, out = sys.argv[1:]

    with open(busybox, "rb") as f:
        bb = f.read()
    if bb[:4] != b"\x7fELF":
        sys.exit(f"{busybox}: not an ELF file")
    with open(init, "rb") as f:
        init_data = f.read()

    c = Cpio()
    for d in ["bin", "dev", "proc", "sys", "tmp", "mnt", "root", "etc"]:
        c.add(d, S_DIR)
    c.add("dev/console", S_CHR, rdev=(5, 1))
    c.add("bin/busybox", S_EXE, bb)
    c.add("bin/sh", S_LNK, b"busybox")
    c.add("init", S_EXE, init_data)

    with open(out, "wb") as f:
        f.write(gzip.compress(c.finish(), mtime=0))


if __name__ == "__main__":
    main()
