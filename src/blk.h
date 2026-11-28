#pragma once
#include <stdbool.h>
#include "virtio.h"

#define BLK_MMIO_BASE   0xd0000000ULL
#define BLK_IRQ         5
#define BLK_QUEUE_SIZE  128

struct blk {
	struct virtio_dev dev;
	int fd;
	char *path;
	uint64_t size;
	uint16_t num_queues;
};

/* num_queues is what the device offers (VIRTIO_BLK_F_MQ); the driver picks how many to use. */
void blk_init(struct blk *b, struct vm *vm, const char *path, int num_queues, bool event_idx);
