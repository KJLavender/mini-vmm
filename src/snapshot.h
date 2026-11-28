#pragma once
#include <stdbool.h>
#include "blk.h"
#include "serial.h"
#include "virtio_state.h"
#include "vm.h"

/* What a restore needs to rebuild the machine before loading state into it. */
struct vm_config {
	uint64_t mem_size;
	int nr_vcpus;
	char disk[512]; /* "" = no virtio-blk */
	int num_queues;
	bool event_idx;
};

/*
 * Snapshot directory:
 *   vmstate.bin  header + TLV sections (config, irqchip, PIT, clock, vCPUs, UART, virtio)
 *   mem.bin      raw guest RAM
 * All vCPUs must be paused (out of KVM_RUN, with pending I/O completed).
 */
bool snapshot_save(const char *dir, const struct vm_config *cfg, struct vm *vm,
		   struct serial *com1, struct blk *blk, enum vq_format fmt);

struct vmstate_sizes {
	size_t vm, vcpu, serial, device;
};
/* Just the vmstate.bin contents, in memory (used by snapshots and Remus checkpoints). */
bool snapshot_vmstate(struct sbuf *b, const struct vm_config *cfg, struct vm *vm,
		      struct serial *com1, struct blk *blk, enum vq_format fmt,
		      struct vmstate_sizes *sz);

struct snapshot;
/* Reads vmstate.bin; fills cfg and returns an fd for mem.bin. */
struct snapshot *snapshot_open(const char *dir, struct vm_config *cfg, int *mem_fd);
/* Machine is built (VM, irqchip, vCPUs with CPUID, devices); load the saved state into it. */
void snapshot_apply(struct snapshot *s, struct vm *vm, struct serial *com1, struct blk *blk);
