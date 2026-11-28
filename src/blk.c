#include "blk.h"

#include <fcntl.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECTOR_SIZE 512
#define BLK_ID      "mini-vmm-blk"

struct blk_req_hdr {
	uint32_t type;
	uint32_t reserved;
	uint64_t sector;
};

static void build_config(struct blk *b, struct virtio_blk_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->capacity = b->size / SECTOR_SIZE;
	cfg->seg_max = BLK_QUEUE_SIZE - 2; /* minus header and status descriptors */
	cfg->num_queues = b->num_queues;
}

static void blk_config_read(struct virtio_dev *d, uint32_t off, uint8_t *data, uint32_t len)
{
	struct virtio_blk_config cfg;
	build_config(d->priv, &cfg);
	memset(data, 0, len);
	if (off < sizeof(cfg))
		memcpy(data, (uint8_t *)&cfg + off, len < sizeof(cfg) - off ? len : sizeof(cfg) - off);
}

static void blk_config_write(struct virtio_dev *d, uint32_t off, const uint8_t *data, uint32_t len)
{
	/* Nothing writable: we do not offer VIRTIO_BLK_F_CONFIG_WCE. */
	(void)d; (void)off; (void)data; (void)len;
}

/* Copy n bytes out of the readable part of a chain, starting at byte offset `skip`. */
static bool chain_read(struct virtq_chain *c, size_t skip, void *dst, size_t n)
{
	uint8_t *out = dst;
	for (int i = 0; i < c->n && n; i++) {
		struct virtq_iov *v = &c->iov[i];
		if (skip >= v->len) {
			skip -= v->len;
			continue;
		}
		if (v->writable)
			return false;
		size_t k = v->len - skip < n ? v->len - skip : n;
		memcpy(out, v->addr + skip, k);
		out += k;
		n -= k;
		skip = 0;
	}
	return n == 0;
}

/*
 * Request layout (virtio 1.x, 5.2.6): 16-byte header (readable), data, 1-byte status
 * (writable, last). Data segments are everything between header and status.
 * Returns the number of bytes written into the chain (used length).
 */
static uint32_t handle_request(struct blk *b, struct virtq_chain *c)
{
	struct blk_req_hdr hdr;
	struct virtq_iov *last = &c->iov[c->n - 1];
	if (!last->writable || last->len < 1 || !chain_read(c, 0, &hdr, sizeof(hdr)))
		return 0; /* malformed: nowhere to put a status */
	uint8_t *status = last->addr + last->len - 1;

	uint64_t pos = hdr.sector * SECTOR_SIZE;
	uint32_t written = 0;
	size_t skip = sizeof(hdr);
	uint8_t st = VIRTIO_BLK_S_OK;

	for (int i = 0; i < c->n && st == VIRTIO_BLK_S_OK; i++) {
		struct virtq_iov *v = &c->iov[i];
		size_t len = v->len;
		uint8_t *p = v->addr;
		if (i == c->n - 1)
			len--; /* status byte */
		if (skip >= len) {
			skip -= len;
			continue;
		}
		p += skip;
		len -= skip;
		skip = 0;

		switch (hdr.type) {
		case VIRTIO_BLK_T_IN:
			if (!v->writable || pos + len > b->size ||
			    pread(b->fd, p, len, pos) != (ssize_t)len)
				st = VIRTIO_BLK_S_IOERR;
			written += len;
			break;
		case VIRTIO_BLK_T_OUT:
			if (v->writable || pos + len > b->size ||
			    pwrite(b->fd, p, len, pos) != (ssize_t)len)
				st = VIRTIO_BLK_S_IOERR;
			break;
		case VIRTIO_BLK_T_GET_ID: {
			char id[VIRTIO_BLK_ID_BYTES] = BLK_ID;
			size_t k = len < sizeof(id) ? len : sizeof(id);
			if (!v->writable)
				st = VIRTIO_BLK_S_IOERR;
			else
				memcpy(p, id, k);
			written += k;
			break;
		}
		default:
			break;
		}
		pos += len;
	}

	if (hdr.type == VIRTIO_BLK_T_FLUSH)
		st = fdatasync(b->fd) == 0 ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
	else if (hdr.type != VIRTIO_BLK_T_IN && hdr.type != VIRTIO_BLK_T_OUT &&
		 hdr.type != VIRTIO_BLK_T_GET_ID)
		st = VIRTIO_BLK_S_UNSUPP;

	*status = st;
	return written + 1;
}

/*
 * Requests are completed synchronously inside the notify, so the queue is always
 * drained when no vCPU is in this function: last_avail_idx == used_idx.
 */
static void blk_queue_notify(struct virtio_dev *d, int q)
{
	struct blk *b = d->priv;
	struct virtq *vq = &d->vqs[q];
	struct virtq_chain c;

	do {
		uint16_t old = vq->used_idx;
		int r;
		while ((r = virtq_pop(d, vq, &c)) > 0)
			virtq_push(d, vq, c.head, handle_request(b, &c));
		if (r < 0)
			return;
		if (!virtq_end_batch(d, vq, old))
			break;
	} while (1);
}

static const struct virtio_dev_ops blk_ops = {
	.config_read = blk_config_read,
	.config_write = blk_config_write,
	.queue_notify = blk_queue_notify,
};

void blk_init(struct blk *b, struct vm *vm, const char *path, int num_queues, bool event_idx)
{
	memset(b, 0, sizeof(*b));
	b->fd = open(path, O_RDWR | O_CLOEXEC);
	if (b->fd < 0)
		die_errno(path);
	struct stat st;
	if (fstat(b->fd, &st) < 0)
		die_errno(path);
	b->path = strdup(path);
	b->size = st.st_size & ~(uint64_t)(SECTOR_SIZE - 1);
	b->num_queues = num_queues;

	uint64_t features = (1ULL << VIRTIO_BLK_F_SEG_MAX) | (1ULL << VIRTIO_BLK_F_FLUSH) |
			    (1ULL << VIRTIO_BLK_F_MQ);
	if (event_idx)
		features |= 1ULL << VIRTIO_RING_F_EVENT_IDX;

	virtio_dev_init(&b->dev, vm, "virtio-blk", VIRTIO_ID_BLOCK, BLK_MMIO_BASE, BLK_IRQ,
			features, num_queues, BLK_QUEUE_SIZE, &blk_ops, b);
}
