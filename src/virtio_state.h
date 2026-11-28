#pragma once
#include "buf.h"
#include "virtio.h"

/*
 * Three encodings of the same virtio-mmio device state:
 *
 *   v0  QEMU style: always VIRTIO_QUEUE_MAX (1024) queue records, used or not.
 *   v1  thesis method: only queues the driver enabled (QueueReady == 1).
 *   v2  v1 minus everything that can be rebuilt: device features (VMM config),
 *       selector registers, and the ring indices (read back from guest memory;
 *       valid because the device is drained when vCPUs are paused).
 */
enum vq_format { VQ_FMT_V0, VQ_FMT_V1, VQ_FMT_V2, VQ_FMT_COUNT };

#define QEMU_VIRTIO_QUEUE_MAX 1024

const char *vq_format_name(enum vq_format f);
int vq_format_parse(const char *s); /* -1 if unknown */

int virtio_enabled_queues(struct virtio_dev *d);

/* Returns false (with a message) if this format cannot represent the current state. */
bool virtio_state_save(struct virtio_dev *d, struct sbuf *b, enum vq_format f);
/* Guest memory must already be in place (v2 reads ring indices from it). */
bool virtio_state_load(struct virtio_dev *d, struct rbuf *r, enum vq_format f);

/* Same information as v1, as JSON text (for comparing serialization cost). */
void virtio_state_json(struct virtio_dev *d, struct sbuf *b);
