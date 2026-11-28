#include "virtio.h"

#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_ring.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MMIO_MAGIC          0x74726976 /* "virt" */
#define MMIO_VERSION_MODERN 2
#define VIRTIO_VENDOR_ID    0x4d564d4d /* "MMVM" */

void virtio_dev_init(struct virtio_dev *d, struct vm *vm, const char *name, uint32_t device_id,
		     uint64_t base, uint32_t irq, uint64_t features, int nqueues,
		     uint16_t queue_size, const struct virtio_dev_ops *ops, void *priv)
{
	memset(d, 0, sizeof(*d));
	pthread_mutex_init(&d->lock, NULL);
	d->vm = vm;
	d->name = name;
	d->device_id = device_id;
	d->base = base;
	d->irq = irq;
	d->device_features = features | (1ULL << VIRTIO_F_VERSION_1);
	d->ops = ops;
	d->priv = priv;
	d->nqueues = nqueues;
	d->vqs = calloc(nqueues, sizeof(*d->vqs));
	for (int i = 0; i < nqueues; i++)
		d->vqs[i].num_max = queue_size;
}

bool virtio_has_feature(struct virtio_dev *d, unsigned bit)
{
	return d->driver_features & (1ULL << bit);
}

void *virtio_gpa(struct virtio_dev *d, uint64_t addr, uint64_t len)
{
	if (addr > d->vm->mem_size || len > d->vm->mem_size - addr)
		return NULL;
	return gpa(d->vm, addr);
}

static void device_broken(struct virtio_dev *d, const char *why)
{
	fprintf(stderr, "\r\nmini-vmm: %s: %s, device needs reset\r\n", d->name, why);
	d->status |= VIRTIO_CONFIG_S_NEEDS_RESET;
}

static void raise_irq(struct virtio_dev *d)
{
	d->interrupt_status |= VIRTIO_MMIO_INT_VRING;
	/* Declared edge-triggered in the DSDT. */
	vm_irq_line(d->vm, d->irq, 1);
	vm_irq_line(d->vm, d->irq, 0);
}

static void reset(struct virtio_dev *d)
{
	d->driver_features = 0;
	d->device_features_sel = d->driver_features_sel = d->queue_sel = 0;
	d->status = 0;
	d->interrupt_status = 0;
	for (int i = 0; i < d->nqueues; i++) {
		uint16_t max = d->vqs[i].num_max;
		memset(&d->vqs[i], 0, sizeof(d->vqs[i]));
		d->vqs[i].num_max = max;
	}
}

static struct virtq *cur_vq(struct virtio_dev *d)
{
	return d->queue_sel < (uint32_t)d->nqueues ? &d->vqs[d->queue_sel] : NULL;
}

/* Ring sizes for a split queue of n entries (virtio 1.x, section 2.7). */
static uint64_t desc_size(uint16_t n)  { return 16ULL * n; }
static uint64_t avail_size(uint16_t n) { return 6 + 2ULL * n; }
static uint64_t used_size(uint16_t n)  { return 6 + 8ULL * n; }

static void queue_set_ready(struct virtio_dev *d, struct virtq *vq, uint32_t v)
{
	if (!v) {
		vq->ready = false;
		return;
	}
	if (!vq->num || vq->num > vq->num_max || (vq->num & (vq->num - 1))) {
		device_broken(d, "bad queue size");
		return;
	}
	if (!virtio_gpa(d, vq->desc, desc_size(vq->num)) ||
	    !virtio_gpa(d, vq->avail, avail_size(vq->num)) ||
	    !virtio_gpa(d, vq->used, used_size(vq->num))) {
		device_broken(d, "ring outside guest memory");
		return;
	}
	vq->ready = true;
}

static void set_status(struct virtio_dev *d, uint32_t v)
{
	if (v == 0) {
		reset(d);
		return;
	}
	if ((v & VIRTIO_CONFIG_S_FEATURES_OK) && !(d->status & VIRTIO_CONFIG_S_FEATURES_OK)) {
		/* Reject feature sets we did not offer or that are not virtio 1.x. */
		if ((d->driver_features & ~d->device_features) ||
		    !(d->driver_features & (1ULL << VIRTIO_F_VERSION_1)))
			v &= ~VIRTIO_CONFIG_S_FEATURES_OK;
	}
	d->status = v | (d->status & VIRTIO_CONFIG_S_NEEDS_RESET);
}

static void set_addr_half(uint64_t *addr, uint32_t v, bool high)
{
	if (high)
		*addr = (*addr & 0xffffffffULL) | ((uint64_t)v << 32);
	else
		*addr = (*addr & ~0xffffffffULL) | v;
}

static uint32_t reg_read(struct virtio_dev *d, uint64_t off)
{
	struct virtq *vq = cur_vq(d);

	switch (off) {
	case VIRTIO_MMIO_MAGIC_VALUE:   return MMIO_MAGIC;
	case VIRTIO_MMIO_VERSION:       return MMIO_VERSION_MODERN;
	case VIRTIO_MMIO_DEVICE_ID:     return d->device_id;
	case VIRTIO_MMIO_VENDOR_ID:     return VIRTIO_VENDOR_ID;
	case VIRTIO_MMIO_DEVICE_FEATURES:
		if (d->device_features_sel > 1)
			return 0;
		return d->device_features >> (32 * d->device_features_sel);
	case VIRTIO_MMIO_QUEUE_NUM_MAX: return vq ? vq->num_max : 0;
	case VIRTIO_MMIO_QUEUE_READY:   return vq ? vq->ready : 0;
	case VIRTIO_MMIO_INTERRUPT_STATUS: return d->interrupt_status;
	case VIRTIO_MMIO_STATUS:        return d->status;
	case VIRTIO_MMIO_CONFIG_GENERATION: return d->config_generation;
	}
	return 0;
}

static void reg_write(struct virtio_dev *d, uint64_t off, uint32_t v)
{
	struct virtq *vq = cur_vq(d);
	bool queue_reg_ok = vq && !vq->ready;

	switch (off) {
	case VIRTIO_MMIO_DEVICE_FEATURES_SEL: d->device_features_sel = v; break;
	case VIRTIO_MMIO_DRIVER_FEATURES_SEL: d->driver_features_sel = v; break;
	case VIRTIO_MMIO_DRIVER_FEATURES:
		if (d->driver_features_sel <= 1 && !(d->status & VIRTIO_CONFIG_S_FEATURES_OK))
			set_addr_half(&d->driver_features, v, d->driver_features_sel);
		break;
	case VIRTIO_MMIO_QUEUE_SEL:   d->queue_sel = v; break;
	case VIRTIO_MMIO_QUEUE_NUM:   if (queue_reg_ok) vq->num = v; break;
	case VIRTIO_MMIO_QUEUE_READY: if (vq) queue_set_ready(d, vq, v); break;
	case VIRTIO_MMIO_QUEUE_DESC_LOW:   if (queue_reg_ok) set_addr_half(&vq->desc, v, false); break;
	case VIRTIO_MMIO_QUEUE_DESC_HIGH:  if (queue_reg_ok) set_addr_half(&vq->desc, v, true); break;
	case VIRTIO_MMIO_QUEUE_AVAIL_LOW:  if (queue_reg_ok) set_addr_half(&vq->avail, v, false); break;
	case VIRTIO_MMIO_QUEUE_AVAIL_HIGH: if (queue_reg_ok) set_addr_half(&vq->avail, v, true); break;
	case VIRTIO_MMIO_QUEUE_USED_LOW:   if (queue_reg_ok) set_addr_half(&vq->used, v, false); break;
	case VIRTIO_MMIO_QUEUE_USED_HIGH:  if (queue_reg_ok) set_addr_half(&vq->used, v, true); break;
	case VIRTIO_MMIO_QUEUE_NOTIFY:
		if (v < (uint32_t)d->nqueues && d->vqs[v].ready &&
		    (d->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
		    !(d->status & VIRTIO_CONFIG_S_NEEDS_RESET))
			d->ops->queue_notify(d, v);
		break;
	case VIRTIO_MMIO_INTERRUPT_ACK: d->interrupt_status &= ~v; break;
	case VIRTIO_MMIO_STATUS:        set_status(d, v); break;
	}
}

void virtio_mmio_access(struct virtio_dev *d, uint64_t off, uint8_t *data, uint32_t len,
			bool is_write)
{
	pthread_mutex_lock(&d->lock);
	if (off >= VIRTIO_MMIO_CONFIG) {
		if (is_write)
			d->ops->config_write(d, off - VIRTIO_MMIO_CONFIG, data, len);
		else
			d->ops->config_read(d, off - VIRTIO_MMIO_CONFIG, data, len);
	} else if (len != 4) {
		/* Registers are 32-bit only (virtio 1.x, 4.2.2.2). */
		if (!is_write)
			memset(data, 0, len);
	} else if (is_write) {
		uint32_t v;
		memcpy(&v, data, 4);
		reg_write(d, off, v);
	} else {
		uint32_t v = reg_read(d, off);
		memcpy(data, &v, 4);
	}
	pthread_mutex_unlock(&d->lock);
}

/* ---- split ring, device side ---- */

static struct vring_avail *avail_ring(struct virtio_dev *d, struct virtq *vq)
{
	return gpa(d->vm, vq->avail);
}

static struct vring_used *used_ring(struct virtio_dev *d, struct virtq *vq)
{
	return gpa(d->vm, vq->used);
}

int virtq_pop(struct virtio_dev *d, struct virtq *vq, struct virtq_chain *c)
{
	struct vring_avail *avail = avail_ring(d, vq);
	/* Pairs with the driver's write barrier before it bumps avail->idx. */
	uint16_t avail_idx = __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE);

	if (avail_idx == vq->last_avail_idx)
		return 0;
	if ((uint16_t)(avail_idx - vq->last_avail_idx) > vq->num) {
		device_broken(d, "avail index jumped too far");
		return -1;
	}

	uint16_t head = avail->ring[vq->last_avail_idx % vq->num];
	vq->last_avail_idx++;

	struct vring_desc *desc = gpa(d->vm, vq->desc);
	uint16_t i = head;
	c->head = head;
	c->n = 0;
	for (;;) {
		if (i >= vq->num || c->n >= VIRTQ_MAX_CHAIN || c->n >= vq->num) {
			device_broken(d, "bad descriptor chain");
			return -1;
		}
		struct vring_desc *de = &desc[i];
		if (de->flags & VRING_DESC_F_INDIRECT) {
			device_broken(d, "indirect descriptor not negotiated");
			return -1;
		}
		uint8_t *p = virtio_gpa(d, de->addr, de->len);
		if (!p) {
			device_broken(d, "descriptor outside guest memory");
			return -1;
		}
		c->iov[c->n++] = (struct virtq_iov){ p, de->len, de->flags & VRING_DESC_F_WRITE };
		if (!(de->flags & VRING_DESC_F_NEXT))
			break;
		i = de->next;
	}
	return 1;
}

void virtq_push(struct virtio_dev *d, struct virtq *vq, uint16_t head, uint32_t len)
{
	struct vring_used *used = used_ring(d, vq);
	struct vring_used_elem *e = &used->ring[vq->used_idx % vq->num];
	e->id = head;
	e->len = len;
	vq->used_idx++;
	/* The element must be visible before the index that publishes it. */
	__atomic_store_n(&used->idx, vq->used_idx, __ATOMIC_RELEASE);
}

void virtio_dump(struct virtio_dev *d)
{
	pthread_mutex_lock(&d->lock);
	fprintf(stderr, "\r\n%s: status=%#x isr=%#x features=%#llx\r\n", d->name, d->status,
		d->interrupt_status, (unsigned long long)d->driver_features);
	for (int i = 0; i < d->nqueues; i++) {
		struct virtq *vq = &d->vqs[i];
		if (!vq->ready)
			continue;
		struct vring_avail *avail = avail_ring(d, vq);
		struct vring_used *used = used_ring(d, vq);
		fprintf(stderr, "  q%d: num=%u last_avail=%u used_idx=%u | guest avail.idx=%u "
			"avail.flags=%#x used.idx=%u used.flags=%#x\r\n", i, vq->num,
			vq->last_avail_idx, vq->used_idx, avail->idx, avail->flags, used->idx,
			used->flags);
	}
	pthread_mutex_unlock(&d->lock);
}

bool virtq_end_batch(struct virtio_dev *d, struct virtq *vq, uint16_t old_used_idx)
{
	struct vring_avail *avail = avail_ring(d, vq);
	struct vring_used *used = used_ring(d, vq);
	bool event_idx = virtio_has_feature(d, VIRTIO_RING_F_EVENT_IDX);
	bool more = false;

	if (event_idx) {
		/* avail_event lives right after used->ring[num]: "kick me after this index". */
		uint16_t *avail_event = (uint16_t *)&used->ring[vq->num];
		__atomic_store_n(avail_event, vq->last_avail_idx, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		/* The driver may have added buffers before seeing the new avail_event. */
		more = __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE) != vq->last_avail_idx;
	}

	if (vq->used_idx != old_used_idx) {
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		bool notify;
		if (event_idx) {
			uint16_t used_event = __atomic_load_n(&avail->ring[vq->num], __ATOMIC_ACQUIRE);
			notify = vring_need_event(used_event, vq->used_idx, old_used_idx);
		} else {
			notify = !(__atomic_load_n(&avail->flags, __ATOMIC_ACQUIRE) &
				   VRING_AVAIL_F_NO_INTERRUPT);
		}
		if (notify)
			raise_irq(d);
	}
	return more;
}
