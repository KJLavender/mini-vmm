#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include "vm.h"

#define VIRTIO_MMIO_SIZE 0x1000
#define VIRTQ_MAX_CHAIN  256

/*
 * Split virtqueue, device side. Everything here except num_max is written by the
 * driver through MMIO registers or advanced by the device while processing.
 */
struct virtq {
	uint16_t num_max;        /* device limit (QueueNumMax), fixed by VMM config */
	uint16_t num;            /* QueueNum chosen by the driver */
	bool ready;              /* QueueReady */
	uint64_t desc, avail, used; /* guest-physical ring addresses */
	uint16_t last_avail_idx; /* device-private: next avail entry to consume */
	uint16_t used_idx;       /* shadow of used->idx (also in guest memory) */
};

/* One descriptor of a chain, already translated to a host pointer. */
struct virtq_iov {
	uint8_t *addr;
	uint32_t len;
	bool writable;
};

struct virtq_chain {
	uint16_t head;
	int n;
	struct virtq_iov iov[VIRTQ_MAX_CHAIN];
};

struct virtio_dev;

struct virtio_dev_ops {
	void (*config_read)(struct virtio_dev *d, uint32_t off, uint8_t *data, uint32_t len);
	void (*config_write)(struct virtio_dev *d, uint32_t off, const uint8_t *data, uint32_t len);
	/* Called with d->lock held when the driver kicks queue q. */
	void (*queue_notify)(struct virtio_dev *d, int q);
};

struct virtio_dev {
	pthread_mutex_t lock;
	struct vm *vm;
	const struct virtio_dev_ops *ops;
	const char *name;
	void *priv;

	uint64_t base;
	uint32_t irq;
	uint32_t device_id;

	uint64_t device_features;
	uint64_t driver_features;
	uint32_t device_features_sel;
	uint32_t driver_features_sel;
	uint32_t queue_sel;
	uint32_t status;
	uint32_t interrupt_status;
	uint32_t config_generation;

	int nqueues;
	struct virtq *vqs;
};

void virtio_dev_init(struct virtio_dev *d, struct vm *vm, const char *name, uint32_t device_id,
		     uint64_t base, uint32_t irq, uint64_t features, int nqueues,
		     uint16_t queue_size, const struct virtio_dev_ops *ops, void *priv);

/* MMIO access at offset within the device's 4 KiB window. */
void virtio_mmio_access(struct virtio_dev *d, uint64_t off, uint8_t *data, uint32_t len,
			bool is_write);

bool virtio_has_feature(struct virtio_dev *d, unsigned bit);

/* Device-side queue processing (call with d->lock held). */
int virtq_pop(struct virtio_dev *d, struct virtq *vq, struct virtq_chain *c);
void virtq_push(struct virtio_dev *d, struct virtq *vq, uint16_t head, uint32_t len);
/* After a batch: publish avail_event (EVENT_IDX) and interrupt the driver if it wants one. */
bool virtq_end_batch(struct virtio_dev *d, struct virtq *vq, uint16_t old_used_idx);

/* Debug: print every enabled queue, device-side and guest-side indices. */
void virtio_dump(struct virtio_dev *d);

/* Translate a guest range; NULL if it is not inside guest RAM. */
void *virtio_gpa(struct virtio_dev *d, uint64_t addr, uint64_t len);
