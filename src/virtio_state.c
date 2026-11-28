#include "virtio_state.h"

#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <stdarg.h>
#include <stdio.h>

static const char *names[VQ_FMT_COUNT] = { "v0", "v1", "v2" };

const char *vq_format_name(enum vq_format f)
{
	return f < VQ_FMT_COUNT ? names[f] : "?";
}

int vq_format_parse(const char *s)
{
	for (int i = 0; i < VQ_FMT_COUNT; i++)
		if (!strcmp(s, names[i]))
			return i;
	return -1;
}

int virtio_enabled_queues(struct virtio_dev *d)
{
	int n = 0;
	for (int i = 0; i < d->nqueues; i++)
		n += d->vqs[i].ready;
	return n;
}

/* ---- pieces shared by the formats ---- */

/* 34 bytes: everything a v0/v1 snapshot keeps about the transport itself. */
static void save_transport_full(struct virtio_dev *d, struct sbuf *b)
{
	sb_u64(b, d->device_features);
	sb_u64(b, d->driver_features);
	sb_u32(b, d->device_features_sel);
	sb_u32(b, d->driver_features_sel);
	sb_u32(b, d->queue_sel);
	sb_u8(b, d->status);
	sb_u8(b, d->interrupt_status);
	sb_u32(b, d->config_generation);
}

static bool load_transport_full(struct virtio_dev *d, struct rbuf *r)
{
	uint64_t dev_features = rb_u64(r);
	d->driver_features = rb_u64(r);
	d->device_features_sel = rb_u32(r);
	d->driver_features_sel = rb_u32(r);
	d->queue_sel = rb_u32(r);
	d->status = rb_u8(r);
	d->interrupt_status = rb_u8(r);
	d->config_generation = rb_u32(r);
	if (dev_features != d->device_features) {
		fprintf(stderr, "mini-vmm: %s: device features changed (%#llx -> %#llx)\n", d->name,
			(unsigned long long)dev_features, (unsigned long long)d->device_features);
		return false;
	}
	return !r->err;
}

/* 31 bytes per queue. */
static void save_queue_full(struct virtq *vq, struct sbuf *b)
{
	sb_u16(b, vq->num);
	sb_u8(b, vq->ready);
	sb_u64(b, vq->desc);
	sb_u64(b, vq->avail);
	sb_u64(b, vq->used);
	sb_u16(b, vq->last_avail_idx);
	sb_u16(b, vq->used_idx);
}

static void load_queue_full(struct virtq *vq, struct rbuf *r)
{
	vq->num = rb_u16(r);
	vq->ready = rb_u8(r);
	vq->desc = rb_u64(r);
	vq->avail = rb_u64(r);
	vq->used = rb_u64(r);
	vq->last_avail_idx = rb_u16(r);
	vq->used_idx = rb_u16(r);
}

/* ---- formats ---- */

static bool save_v0(struct virtio_dev *d, struct sbuf *b)
{
	static const struct virtq empty;
	save_transport_full(d, b);
	for (int i = 0; i < QEMU_VIRTIO_QUEUE_MAX; i++)
		save_queue_full(i < d->nqueues ? &d->vqs[i] : (struct virtq *)&empty, b);
	return true;
}

static bool load_v0(struct virtio_dev *d, struct rbuf *r)
{
	if (!load_transport_full(d, r))
		return false;
	for (int i = 0; i < QEMU_VIRTIO_QUEUE_MAX; i++) {
		struct virtq tmp = { 0 };
		struct virtq *vq = i < d->nqueues ? &d->vqs[i] : &tmp;
		load_queue_full(vq, r);
		if (i >= d->nqueues && tmp.ready) {
			fprintf(stderr, "mini-vmm: %s: snapshot has queue %d enabled, device has %d\n",
				d->name, i, d->nqueues);
			return false;
		}
	}
	return !r->err;
}

static bool save_v1(struct virtio_dev *d, struct sbuf *b)
{
	save_transport_full(d, b);
	sb_u16(b, virtio_enabled_queues(d));
	for (int i = 0; i < d->nqueues; i++) {
		if (!d->vqs[i].ready)
			continue;
		sb_u16(b, i);
		save_queue_full(&d->vqs[i], b);
	}
	return true;
}

static bool load_queue_index(struct virtio_dev *d, struct rbuf *r, struct virtq **vq)
{
	uint16_t idx = rb_u16(r);
	if (r->err || idx >= d->nqueues) {
		fprintf(stderr, "mini-vmm: %s: bad queue index %u in snapshot\n", d->name, idx);
		return false;
	}
	*vq = &d->vqs[idx];
	return true;
}

static bool load_v1(struct virtio_dev *d, struct rbuf *r)
{
	if (!load_transport_full(d, r))
		return false;
	uint16_t n = rb_u16(r);
	for (int i = 0; i < n; i++) {
		struct virtq *vq;
		if (!load_queue_index(d, r, &vq))
			return false;
		load_queue_full(vq, r);
	}
	return !r->err;
}

static bool save_v2(struct virtio_dev *d, struct sbuf *b)
{
	static bool warned;
	if (!(d->status & VIRTIO_CONFIG_S_DRIVER_OK) && !warned) {
		warned = true;
		fprintf(stderr, "mini-vmm: %s: warning: v2 drops selector registers but the driver "
			"is still initializing (status %#x)\n", d->name, d->status);
	}

	for (int i = 0; i < d->nqueues; i++) {
		struct virtq *vq = &d->vqs[i];
		if (vq->ready && vq->last_avail_idx != vq->used_idx) {
			fprintf(stderr, "mini-vmm: %s: queue %d has %u in-flight requests, "
				"v2 needs a drained device\n", d->name, i,
				(uint16_t)(vq->last_avail_idx - vq->used_idx));
			return false;
		}
	}

	sb_u64(b, d->driver_features);
	sb_u8(b, d->status);
	sb_u8(b, d->interrupt_status);
	sb_u32(b, d->config_generation);
	sb_u16(b, virtio_enabled_queues(d));
	for (int i = 0; i < d->nqueues; i++) {
		struct virtq *vq = &d->vqs[i];
		if (!vq->ready)
			continue;
		sb_u16(b, i);
		sb_u16(b, vq->num);
		sb_u64(b, vq->desc);
		sb_u64(b, vq->avail);
		sb_u64(b, vq->used);
	}
	return true;
}

static bool load_v2(struct virtio_dev *d, struct rbuf *r)
{
	d->driver_features = rb_u64(r);
	d->status = rb_u8(r);
	d->interrupt_status = rb_u8(r);
	d->config_generation = rb_u32(r);
	d->device_features_sel = d->driver_features_sel = d->queue_sel = 0;

	uint16_t n = rb_u16(r);
	for (int i = 0; i < n; i++) {
		struct virtq *vq;
		if (!load_queue_index(d, r, &vq))
			return false;
		vq->num = rb_u16(r);
		vq->desc = rb_u64(r);
		vq->avail = rb_u64(r);
		vq->used = rb_u64(r);
		vq->ready = true;

		/* Rebuild the indices from the used ring in guest memory. */
		struct vring_used *used = virtio_gpa(d, vq->used, 4);
		if (!used) {
			fprintf(stderr, "mini-vmm: %s: used ring outside guest memory\n", d->name);
			return false;
		}
		vq->used_idx = used->idx;
		vq->last_avail_idx = vq->used_idx; /* drained at snapshot time */

		/*
		 * With EVENT_IDX the device also publishes last_avail_idx itself as avail_event
		 * (after used->ring[num]), so it is in guest memory even without draining.
		 */
		if (virtio_has_feature(d, VIRTIO_RING_F_EVENT_IDX)) {
			uint16_t *avail_event = virtio_gpa(d, vq->used + 4 + 8ULL * vq->num, 2);
			if (avail_event && *avail_event != vq->last_avail_idx)
				fprintf(stderr, "mini-vmm: %s: avail_event %u != rebuilt last_avail %u\n",
					d->name, *avail_event, vq->last_avail_idx);
		}
	}
	return !r->err;
}

bool virtio_state_save(struct virtio_dev *d, struct sbuf *b, enum vq_format f)
{
	switch (f) {
	case VQ_FMT_V0: return save_v0(d, b);
	case VQ_FMT_V1: return save_v1(d, b);
	case VQ_FMT_V2: return save_v2(d, b);
	default: return false;
	}
}

bool virtio_state_load(struct virtio_dev *d, struct rbuf *r, enum vq_format f)
{
	switch (f) {
	case VQ_FMT_V0: return load_v0(d, r);
	case VQ_FMT_V1: return load_v1(d, r);
	case VQ_FMT_V2: return load_v2(d, r);
	default: return false;
	}
}

static void sb_printf(struct sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(struct sbuf *b, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	sb_put(b, tmp, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp) - 1);
}

void virtio_state_json(struct virtio_dev *d, struct sbuf *b)
{
	sb_printf(b, "{\"device_features\":%llu,\"driver_features\":%llu,"
		  "\"device_features_sel\":%u,\"driver_features_sel\":%u,\"queue_sel\":%u,"
		  "\"status\":%u,\"interrupt_status\":%u,\"config_generation\":%u,\"queues\":[",
		  (unsigned long long)d->device_features, (unsigned long long)d->driver_features,
		  d->device_features_sel, d->driver_features_sel, d->queue_sel, d->status,
		  d->interrupt_status, d->config_generation);
	bool first = true;
	for (int i = 0; i < d->nqueues; i++) {
		struct virtq *vq = &d->vqs[i];
		if (!vq->ready)
			continue;
		sb_printf(b, "%s{\"index\":%d,\"num\":%u,\"ready\":true,\"desc\":%llu,\"avail\":%llu,"
			  "\"used\":%llu,\"last_avail_idx\":%u,\"used_idx\":%u}",
			  first ? "" : ",", i, vq->num, (unsigned long long)vq->desc,
			  (unsigned long long)vq->avail, (unsigned long long)vq->used,
			  vq->last_avail_idx, vq->used_idx);
		first = false;
	}
	sb_printf(b, "]}");
}
