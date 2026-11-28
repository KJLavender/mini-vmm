CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu11
LDLIBS  += -lpthread

BUILD   := build
SRCS    := $(wildcard src/*.c)
OBJS    := $(SRCS:src/%.c=$(BUILD)/%.o)

# Any statically linked busybox works: drop one at vendor/busybox,
# or install one (Ubuntu: apt install busybox-static).
BUSYBOX ?= $(firstword $(wildcard vendor/busybox) $(shell command -v busybox))
VCPUS   ?= 2
# The WSL2 kernel shipped with Windows is a regular x86-64 bzImage.
KERNEL  ?= /mnt/c/Program Files/WSL/tools/kernel

all: $(BUILD)/mini-vmm $(BUILD)/hello16.bin $(BUILD)/hello64.bin

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/mini-vmm: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# Guest blobs: flat binaries linked at the address the VMM loads them to.
$(BUILD)/hello16.bin: guest/hello16.s | $(BUILD)
	as --32 -o $(BUILD)/hello16.o $<
	ld -m elf_i386 -Ttext=0x1000 -e _start --oformat binary -o $@ $(BUILD)/hello16.o

$(BUILD)/hello64.bin: guest/hello64.s | $(BUILD)
	as --64 -o $(BUILD)/hello64.o $<
	ld -m elf_x86_64 -Ttext=0x100000 -e _start --oformat binary -o $@ $(BUILD)/hello64.o

$(BUILD)/initramfs.cpio.gz: guest/init tools/mkinitramfs.py | $(BUILD)
	@test -n "$(BUSYBOX)" || { echo "need a static busybox: make BUSYBOX=/path/to/busybox"; exit 1; }
	python3 tools/mkinitramfs.py "$(BUSYBOX)" guest/init $@

initramfs: $(BUILD)/initramfs.cpio.gz

# 64 MiB ext4 image for the virtio-blk device. Never overwritten once it exists.
$(BUILD)/disk.img: | $(BUILD)
	truncate -s 64M $@
	mkfs.ext4 -q -F $@

disk: $(BUILD)/disk.img

run-m1: $(BUILD)/mini-vmm $(BUILD)/hello16.bin
	$(BUILD)/mini-vmm real $(BUILD)/hello16.bin

run-m2: $(BUILD)/mini-vmm $(BUILD)/hello64.bin
	$(BUILD)/mini-vmm long $(BUILD)/hello64.bin

SNAPDIR ?= /tmp/mini-vmm-snap
FORMAT  ?= v1

run-linux: $(BUILD)/mini-vmm $(BUILD)/initramfs.cpio.gz $(BUILD)/disk.img
	$(BUILD)/mini-vmm linux -k "$(KERNEL)" -i $(BUILD)/initramfs.cpio.gz -n $(VCPUS) \
		-d $(BUILD)/disk.img -S $(SNAPDIR) -F $(FORMAT)

run-restore: $(BUILD)/mini-vmm
	$(BUILD)/mini-vmm restore $(SNAPDIR) -S $(SNAPDIR) -F $(FORMAT)

clean:
	rm -rf $(BUILD)

.PHONY: all initramfs disk run-m1 run-m2 run-linux run-restore clean
