#include "snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SNAP_MAGIC   "MVMMSNP1"
#define SNAP_VERSION 1

#define MSR_IA32_TSC_DEADLINE 0x6e0
#define TIMING_ITERS 20000

enum section_id {
	SEC_CONFIG = 1,
	SEC_IRQCHIP = 2, /* instance = KVM irqchip id: 0 PIC master, 1 PIC slave, 2 IOAPIC */
	SEC_PIT = 3,
	SEC_CLOCK = 4,
	SEC_VCPU = 5,    /* instance = vCPU id */
	SEC_SERIAL = 6,
	SEC_VIRTIO = 7,  /* instance 0 = virtio-blk */
};

struct snapshot {
	uint8_t *data;
	size_t len;
	enum vq_format fmt;
	struct timespec t_start;
};

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static double ms_since(struct timespec *t0)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0->tv_sec) * 1e3 + (t.tv_nsec - t0->tv_nsec) / 1e6;
}

static void vcpu_ioctl(struct vcpu *v, unsigned long req, void *arg, const char *name)
{
	if (ioctl(v->fd, req, arg) < 0)
		die("vCPU %d: %s: %s", v->id, name, strerror(errno));
}
#define VCPU_IOCTL(v, req, arg) vcpu_ioctl(v, req, arg, #req)

static void vm_ioctl(struct vm *vm, unsigned long req, void *arg, const char *name)
{
	if (ioctl(vm->fd, req, arg) < 0)
		die("%s: %s", name, strerror(errno));
}
#define VM_IOCTL(vm, req, arg) vm_ioctl(vm, req, arg, #req)

/* ---- section framing ---- */

static size_t sec_begin(struct sbuf *b, uint32_t id, uint32_t inst)
{
	sb_u32(b, id);
	sb_u32(b, inst);
	sb_u32(b, 0); /* length, patched by sec_end */
	return b->len;
}

static size_t sec_end(struct sbuf *b, size_t start)
{
	uint32_t len = b->len - start;
	memcpy(b->p + start - 4, &len, 4);
	return len;
}

static void put_blob(struct sbuf *b, const void *p, uint32_t n)
{
	sb_u32(b, n);
	sb_put(b, p, n);
}

static void get_blob(struct rbuf *r, void *dst, uint32_t n, const char *what)
{
	uint32_t len = rb_u32(r);
	if (len != n)
		die("snapshot: %s is %u bytes, expected %u (different KVM headers?)", what, len, n);
	rb_get(r, dst, n);
}

/* ---- vCPU ---- */

static uint32_t xsave_size(struct vm *vm)
{
	int cap = ioctl(vm->kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE2);
	return cap > (int)sizeof(struct kvm_xsave) ? (uint32_t)cap : sizeof(struct kvm_xsave);
}

/*
 * All MSRs KVM lists that this vCPU can actually read (unreadable ones are dropped).
 * The filtered index list is cached: Remus checkpoints call this every few ms.
 */
static struct kvm_msrs *msr_cache;

static struct kvm_msrs *read_msrs(struct vm *vm, struct vcpu *v)
{
	if (msr_cache) {
		size_t sz = sizeof(*msr_cache) + msr_cache->nmsrs * sizeof(struct kvm_msr_entry);
		struct kvm_msrs *m = malloc(sz);
		memcpy(m, msr_cache, sz);
		if (ioctl(v->fd, KVM_GET_MSRS, m) == (int)m->nmsrs)
			return m;
		free(m); /* this vCPU differs: fall back to probing */
	}

	struct kvm_msr_list probe = { .nmsrs = 0 };
	ioctl(vm->kvm_fd, KVM_GET_MSR_INDEX_LIST, &probe);
	struct kvm_msr_list *list = malloc(sizeof(*list) + probe.nmsrs * sizeof(uint32_t));
	list->nmsrs = probe.nmsrs;
	if (ioctl(vm->kvm_fd, KVM_GET_MSR_INDEX_LIST, list) < 0)
		die_errno("KVM_GET_MSR_INDEX_LIST");

	struct kvm_msrs *m = calloc(1, sizeof(*m) + list->nmsrs * sizeof(struct kvm_msr_entry));
	m->nmsrs = list->nmsrs;
	for (uint32_t i = 0; i < list->nmsrs; i++)
		m->entries[i].index = list->indices[i];
	free(list);

	for (;;) {
		int n = ioctl(v->fd, KVM_GET_MSRS, m);
		if (n < 0)
			die_errno("KVM_GET_MSRS");
		if ((uint32_t)n == m->nmsrs) {
			if (!msr_cache) {
				size_t sz = sizeof(*m) + m->nmsrs * sizeof(struct kvm_msr_entry);
				msr_cache = malloc(sz);
				memcpy(msr_cache, m, sz);
			}
			return m;
		}
		/* entries[n] failed: drop it and retry. */
		memmove(&m->entries[n], &m->entries[n + 1],
			(m->nmsrs - n - 1) * sizeof(struct kvm_msr_entry));
		m->nmsrs--;
	}
}

static void save_vcpu(struct sbuf *b, struct vm *vm, struct vcpu *v)
{
	struct kvm_mp_state mp;
	struct kvm_regs regs;
	struct kvm_sregs sregs;
	struct kvm_xcrs xcrs;
	struct kvm_debugregs dbg;
	struct kvm_lapic_state lapic;
	struct kvm_vcpu_events ev;

	VCPU_IOCTL(v, KVM_GET_MP_STATE, &mp);
	VCPU_IOCTL(v, KVM_GET_REGS, &regs);
	VCPU_IOCTL(v, KVM_GET_SREGS, &sregs);
	VCPU_IOCTL(v, KVM_GET_XCRS, &xcrs);
	VCPU_IOCTL(v, KVM_GET_DEBUGREGS, &dbg);
	VCPU_IOCTL(v, KVM_GET_LAPIC, &lapic);
	VCPU_IOCTL(v, KVM_GET_VCPU_EVENTS, &ev);

	uint32_t xs = xsave_size(vm);
	void *xsave = calloc(1, xs);
	if (xs > sizeof(struct kvm_xsave))
		VCPU_IOCTL(v, KVM_GET_XSAVE2, xsave);
	else
		VCPU_IOCTL(v, KVM_GET_XSAVE, xsave);

	struct kvm_msrs *msrs = read_msrs(vm, v);

	put_blob(b, &mp, sizeof(mp));
	put_blob(b, &regs, sizeof(regs));
	put_blob(b, &sregs, sizeof(sregs));
	put_blob(b, xsave, xs);
	put_blob(b, &xcrs, sizeof(xcrs));
	put_blob(b, &dbg, sizeof(dbg));
	put_blob(b, &lapic, sizeof(lapic));
	put_blob(b, &ev, sizeof(ev));
	put_blob(b, msrs, sizeof(*msrs) + msrs->nmsrs * sizeof(struct kvm_msr_entry));
	free(xsave);
	free(msrs);
}

/* KVM_SET_MSRS stops at the first MSR it rejects; report it and carry on with the rest. */
static void set_msrs(struct vcpu *v, struct kvm_msrs *m)
{
	while (m->nmsrs) {
		int n = ioctl(v->fd, KVM_SET_MSRS, m);
		if (n < 0)
			die("vCPU %d: KVM_SET_MSRS: %s", v->id, strerror(errno));
		if ((uint32_t)n == m->nmsrs)
			return;
		fprintf(stderr, "mini-vmm: vCPU %d: MSR %#x not restorable, skipped\n", v->id,
			m->entries[n].index);
		memmove(&m->entries[0], &m->entries[n + 1],
			(m->nmsrs - n - 1) * sizeof(struct kvm_msr_entry));
		m->nmsrs -= n + 1;
	}
}

/* Order follows QEMU's kvm_arch_put_registers(); the TSC deadline MSR goes after the LAPIC. */
static void load_vcpu(struct rbuf *r, struct vm *vm, struct vcpu *v)
{
	struct kvm_mp_state mp;
	struct kvm_regs regs;
	struct kvm_sregs sregs;
	struct kvm_xcrs xcrs;
	struct kvm_debugregs dbg;
	struct kvm_lapic_state lapic;
	struct kvm_vcpu_events ev;

	get_blob(r, &mp, sizeof(mp), "mp_state");
	get_blob(r, &regs, sizeof(regs), "regs");
	get_blob(r, &sregs, sizeof(sregs), "sregs");
	uint32_t xs = xsave_size(vm);
	void *xsave = calloc(1, xs);
	get_blob(r, xsave, xs, "xsave");
	get_blob(r, &xcrs, sizeof(xcrs), "xcrs");
	get_blob(r, &dbg, sizeof(dbg), "debugregs");
	get_blob(r, &lapic, sizeof(lapic), "lapic");
	get_blob(r, &ev, sizeof(ev), "vcpu_events");
	uint32_t mlen = rb_u32(r);
	if (r->err || mlen < sizeof(struct kvm_msrs))
		die("snapshot: truncated MSR list");
	struct kvm_msrs *msrs = malloc(mlen);
	rb_get(r, msrs, mlen);
	if (r->err)
		die("snapshot: truncated vCPU %d section", v->id);

	/* Split off the TSC deadline. */
	struct kvm_msrs *late = calloc(1, sizeof(*late) + sizeof(struct kvm_msr_entry));
	for (uint32_t i = 0; i < msrs->nmsrs; i++) {
		if (msrs->entries[i].index == MSR_IA32_TSC_DEADLINE) {
			late->entries[late->nmsrs++] = msrs->entries[i];
			msrs->entries[i] = msrs->entries[--msrs->nmsrs];
			break;
		}
	}

	VCPU_IOCTL(v, KVM_SET_REGS, &regs);
	VCPU_IOCTL(v, KVM_SET_XSAVE, xsave);
	VCPU_IOCTL(v, KVM_SET_XCRS, &xcrs);
	VCPU_IOCTL(v, KVM_SET_SREGS, &sregs);
	set_msrs(v, msrs);
	VCPU_IOCTL(v, KVM_SET_VCPU_EVENTS, &ev);
	VCPU_IOCTL(v, KVM_SET_MP_STATE, &mp);
	VCPU_IOCTL(v, KVM_SET_LAPIC, &lapic);
	set_msrs(v, late);
	VCPU_IOCTL(v, KVM_SET_DEBUGREGS, &dbg);

	free(xsave);
	free(msrs);
	free(late);
}

/* ---- UART ---- */

static void save_serial(struct sbuf *b, struct serial *s)
{
	sb_u8(b, s->ier);
	sb_u8(b, s->lcr);
	sb_u8(b, s->mcr);
	sb_u8(b, s->scr);
	sb_u8(b, s->fcr);
	sb_u8(b, s->dll);
	sb_u8(b, s->dlm);
	sb_u8(b, s->thr_empty_pending);
	sb_u16(b, s->rx_count);
	for (unsigned i = 0; i < s->rx_count; i++)
		sb_u8(b, s->rx[(s->rx_head + i) % SERIAL_RX_SIZE]);
}

static void load_serial(struct rbuf *r, struct serial *s)
{
	s->ier = rb_u8(r);
	s->lcr = rb_u8(r);
	s->mcr = rb_u8(r);
	s->scr = rb_u8(r);
	s->fcr = rb_u8(r);
	s->dll = rb_u8(r);
	s->dlm = rb_u8(r);
	s->thr_empty_pending = rb_u8(r);
	s->rx_head = 0;
	s->rx_count = rb_u16(r);
	if (s->rx_count > SERIAL_RX_SIZE)
		die("snapshot: bad UART RX count");
	rb_get(r, s->rx, s->rx_count);
}

/* ---- save ---- */

static bool write_file(const char *path, const void *p, size_t n)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		fprintf(stderr, "mini-vmm: %s: %s\n", path, strerror(errno));
		return false;
	}
	const uint8_t *q = p;
	while (n) {
		ssize_t w = write(fd, q, n > (64u << 20) ? (64u << 20) : n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "mini-vmm: %s: %s\n", path, strerror(errno));
			close(fd);
			return false;
		}
		q += w;
		n -= w;
	}
	close(fd);
	return true;
}

static bool pwrite_all(int fd, const uint8_t *p, size_t n, off_t off)
{
	while (n) {
		ssize_t w = pwrite(fd, p, n, off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return false;
		p += w;
		n -= w;
		off += w;
	}
	return true;
}

static bool page_is_zero(const uint8_t *p)
{
	const uint64_t *w = (const uint64_t *)p;
	for (size_t i = 0; i < GUEST_PAGE_SIZE / 8; i++)
		if (w[i])
			return false;
	return true;
}

/*
 * Guest RAM, with all-zero pages left as holes in the file. Most of a fresh guest's RAM
 * was never touched; reading it maps the kernel's shared zero page, so the check is cheap.
 * Restore needs no change: holes read back as zeros.
 */
static bool write_mem_sparse(const char *path, const uint8_t *mem, size_t size, size_t *written)
{
	const size_t max_run = 64u << 20;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || ftruncate(fd, size) < 0) {
		fprintf(stderr, "mini-vmm: %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return false;
	}

	size_t start = 0, len = 0;
	*written = 0;
	for (size_t off = 0; off < size; off += GUEST_PAGE_SIZE) {
		bool zero = page_is_zero(mem + off);
		if (!zero) {
			if (!len)
				start = off;
			len += GUEST_PAGE_SIZE;
		}
		if (len && (zero || len >= max_run || off + GUEST_PAGE_SIZE >= size)) {
			if (!pwrite_all(fd, mem + start, len, start)) {
				fprintf(stderr, "mini-vmm: %s: %s\n", path, strerror(errno));
				close(fd);
				return false;
			}
			*written += len;
			len = 0;
		}
	}
	close(fd);
	return true;
}

static double time_device_save(struct virtio_dev *d, enum vq_format fmt, bool json, size_t *bytes)
{
	struct sbuf b = { 0 };
	double t0 = now_ms();
	for (int i = 0; i < TIMING_ITERS; i++) {
		b.len = 0;
		if (json)
			virtio_state_json(d, &b);
		else
			virtio_state_save(d, &b, fmt);
	}
	double ns = (now_ms() - t0) * 1e6 / TIMING_ITERS;
	*bytes = b.len;
	free(b.p);
	return ns;
}

bool snapshot_vmstate(struct sbuf *b, const struct vm_config *cfg, struct vm *vm,
		      struct serial *com1, struct blk *blk, enum vq_format fmt,
		      struct vmstate_sizes *sz)
{
	size_t s;
	memset(sz, 0, sizeof(*sz));
	sb_put(b, SNAP_MAGIC, 8);
	sb_u32(b, SNAP_VERSION);
	sb_u32(b, fmt);

	s = sec_begin(b, SEC_CONFIG, 0);
	sb_u64(b, cfg->mem_size);
	sb_u32(b, cfg->nr_vcpus);
	sb_u32(b, cfg->num_queues);
	sb_u8(b, cfg->event_idx);
	sb_u16(b, strlen(cfg->disk));
	sb_put(b, cfg->disk, strlen(cfg->disk));
	sec_end(b, s);

	/* VM-wide interrupt controllers, PIT and clock. */
	for (uint32_t chip = 0; chip < 3; chip++) {
		struct kvm_irqchip ic = { .chip_id = chip };
		VM_IOCTL(vm, KVM_GET_IRQCHIP, &ic);
		s = sec_begin(b, SEC_IRQCHIP, chip);
		sb_put(b, &ic, sizeof(ic));
		sz->vm += sec_end(b, s);
	}
	struct kvm_pit_state2 pit;
	VM_IOCTL(vm, KVM_GET_PIT2, &pit);
	s = sec_begin(b, SEC_PIT, 0);
	sb_put(b, &pit, sizeof(pit));
	sz->vm += sec_end(b, s);
	struct kvm_clock_data clock = { 0 };
	VM_IOCTL(vm, KVM_GET_CLOCK, &clock);
	s = sec_begin(b, SEC_CLOCK, 0);
	sb_put(b, &clock, sizeof(clock));
	sz->vm += sec_end(b, s);

	for (int i = 0; i < vm->nr_vcpus; i++) {
		s = sec_begin(b, SEC_VCPU, i);
		save_vcpu(b, vm, &vm->vcpus[i]);
		sz->vcpu += sec_end(b, s);
	}

	s = sec_begin(b, SEC_SERIAL, 0);
	save_serial(b, com1);
	sz->serial = sec_end(b, s);

	if (blk) {
		s = sec_begin(b, SEC_VIRTIO, 0);
		if (!virtio_state_save(&blk->dev, b, fmt))
			return false;
		sz->device = sec_end(b, s);
	}
	return true;
}

bool snapshot_save(const char *dir, const struct vm_config *cfg, struct vm *vm,
		   struct serial *com1, struct blk *blk, enum vq_format fmt)
{
	double t0 = now_ms();
	if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
		fprintf(stderr, "mini-vmm: mkdir %s: %s\n", dir, strerror(errno));
		return false;
	}

	struct sbuf b = { 0 };
	struct vmstate_sizes sz;
	if (!snapshot_vmstate(&b, cfg, vm, com1, blk, fmt, &sz))
		return false;
	size_t vm_bytes = sz.vm, vcpu_bytes = sz.vcpu, serial_bytes = sz.serial;

	size_t dev_bytes = sz.device, json_bytes = 0;
	double dev_ns = 0, json_ns = 0, timing_ms = 0;
	if (blk) {
		/* Repeat the device serialization to get a stable per-call figure. */
		double tt = now_ms();
		dev_ns = time_device_save(&blk->dev, fmt, false, &dev_bytes);
		json_ns = time_device_save(&blk->dev, fmt, true, &json_bytes);
		timing_ms = now_ms() - tt;
	}

	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/vmstate.bin", dir);
	if (!write_file(path, b.p, b.len))
		return false;

	double tm = now_ms();
	snprintf(path, sizeof(path), "%s/mem.bin", dir);
	size_t mem_written;
	if (!write_mem_sparse(path, vm->mem, vm->mem_size, &mem_written))
		return false;
	double mem_ms = now_ms() - tm;

	fprintf(stderr,
		"\r\nmini-vmm: snapshot saved to %s (format %s)\r\n"
		"STAT op=save fmt=%s vcpus=%d queues=%d/%d event_idx=%d "
		"dev_bytes=%zu dev_ns=%.0f json_bytes=%zu json_ns=%.0f "
		"vcpu_bytes=%zu vm_bytes=%zu serial_bytes=%zu vmstate_bytes=%zu "
		"mem_bytes=%llu mem_written=%zu mem_ms=%.1f total_ms=%.1f\r\n",
		dir, vq_format_name(fmt), vq_format_name(fmt), vm->nr_vcpus,
		blk ? virtio_enabled_queues(&blk->dev) : 0, blk ? blk->dev.nqueues : 0,
		cfg->event_idx, dev_bytes, dev_ns, json_bytes, json_ns, vcpu_bytes, vm_bytes,
		serial_bytes, b.len, (unsigned long long)vm->mem_size, mem_written, mem_ms,
		now_ms() - t0 - timing_ms);
	free(b.p);
	return true;
}

/* ---- restore ---- */

static uint8_t *read_all(const char *path, size_t *len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die_errno(path);
	struct stat st;
	fstat(fd, &st);
	uint8_t *p = malloc(st.st_size);
	size_t done = 0;
	while (done < (size_t)st.st_size) {
		ssize_t n = read(fd, p + done, st.st_size - done);
		if (n <= 0)
			die_errno(path);
		done += n;
	}
	close(fd);
	*len = done;
	return p;
}

/* Walk sections; calls fn for each. */
static void for_each_section(struct snapshot *s,
			     void (*fn)(void *ctx, uint32_t id, uint32_t inst, struct rbuf *r),
			     void *ctx)
{
	struct rbuf r = { .p = s->data, .len = s->len, .off = 16 };
	while (r.off < r.len) {
		uint32_t id = rb_u32(&r), inst = rb_u32(&r), len = rb_u32(&r);
		if (r.err || r.off + len > r.len)
			die("snapshot: truncated vmstate.bin");
		struct rbuf sec = { .p = r.p + r.off, .len = len };
		fn(ctx, id, inst, &sec);
		if (sec.err)
			die("snapshot: section %u/%u is malformed", id, inst);
		r.off += len;
	}
}

static void read_config(void *ctx, uint32_t id, uint32_t inst, struct rbuf *r)
{
	struct vm_config *cfg = ctx;
	(void)inst;
	if (id != SEC_CONFIG)
		return;
	cfg->mem_size = rb_u64(r);
	cfg->nr_vcpus = rb_u32(r);
	cfg->num_queues = rb_u32(r);
	cfg->event_idx = rb_u8(r);
	uint16_t n = rb_u16(r);
	if (n >= sizeof(cfg->disk))
		die("snapshot: disk path too long");
	rb_get(r, cfg->disk, n);
	cfg->disk[n] = 0;
}

struct snapshot *snapshot_open(const char *dir, struct vm_config *cfg, int *mem_fd)
{
	struct snapshot *s = calloc(1, sizeof(*s));
	clock_gettime(CLOCK_MONOTONIC, &s->t_start);
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/vmstate.bin", dir);
	s->data = read_all(path, &s->len);
	if (s->len < 16 || memcmp(s->data, SNAP_MAGIC, 8))
		die("%s: not a mini-vmm snapshot", path);
	uint32_t ver, fmt;
	memcpy(&ver, s->data + 8, 4);
	memcpy(&fmt, s->data + 12, 4);
	if (ver != SNAP_VERSION || fmt >= VQ_FMT_COUNT)
		die("%s: unsupported version %u / format %u", path, ver, fmt);
	s->fmt = fmt;

	memset(cfg, 0, sizeof(*cfg));
	for_each_section(s, read_config, cfg);
	if (!cfg->mem_size || cfg->nr_vcpus < 1 || cfg->nr_vcpus > MAX_VCPUS)
		die("%s: bad config section", path);

	snprintf(path, sizeof(path), "%s/mem.bin", dir);
	*mem_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (*mem_fd < 0)
		die_errno(path);
	struct stat st;
	fstat(*mem_fd, &st);
	if ((uint64_t)st.st_size != cfg->mem_size)
		die("%s: size %lld, expected %llu", path, (long long)st.st_size,
		    (unsigned long long)cfg->mem_size);
	return s;
}

struct apply_ctx {
	struct snapshot *s;
	struct vm *vm;
	struct serial *com1;
	struct blk *blk;
	size_t dev_bytes;
	double dev_ns;
	double timing_ms; /* extra repetitions done only for measurement */
};

static void apply_section(void *p, uint32_t id, uint32_t inst, struct rbuf *r)
{
	struct apply_ctx *c = p;

	switch (id) {
	case SEC_IRQCHIP: {
		struct kvm_irqchip ic;
		rb_get(r, &ic, sizeof(ic));
		if (ic.chip_id != inst)
			die("snapshot: irqchip id mismatch");
		VM_IOCTL(c->vm, KVM_SET_IRQCHIP, &ic);
		break;
	}
	case SEC_PIT: {
		struct kvm_pit_state2 pit;
		rb_get(r, &pit, sizeof(pit));
		VM_IOCTL(c->vm, KVM_SET_PIT2, &pit);
		break;
	}
	case SEC_CLOCK: {
		struct kvm_clock_data clock;
		rb_get(r, &clock, sizeof(clock));
		clock.flags = 0; /* only the clock value itself */
		VM_IOCTL(c->vm, KVM_SET_CLOCK, &clock);
		break;
	}
	case SEC_VCPU:
		if ((int)inst >= c->vm->nr_vcpus)
			die("snapshot: vCPU %u does not exist", inst);
		load_vcpu(r, c->vm, &c->vm->vcpus[inst]);
		break;
	case SEC_SERIAL:
		load_serial(r, c->com1);
		break;
	case SEC_VIRTIO: {
		if (!c->blk)
			die("snapshot: has virtio-blk state but no disk");
		c->dev_bytes = r->len;
		double t0 = now_ms();
		for (int i = 0; i < TIMING_ITERS; i++) {
			struct rbuf rr = *r;
			if (!virtio_state_load(&c->blk->dev, &rr, c->s->fmt))
				die("snapshot: cannot load virtio-blk state (format %s)",
				    vq_format_name(c->s->fmt));
			if (i == TIMING_ITERS - 1)
				*r = rr;
		}
		double loop_ms = now_ms() - t0;
		c->dev_ns = loop_ms * 1e6 / TIMING_ITERS;
		c->timing_ms = loop_ms - c->dev_ns / 1e6;
		break;
	}
	}
}

void snapshot_apply(struct snapshot *s, struct vm *vm, struct serial *com1, struct blk *blk)
{
	struct apply_ctx c = { .s = s, .vm = vm, .com1 = com1, .blk = blk };
	for_each_section(s, apply_section, &c);
	fprintf(stderr,
		"mini-vmm: restored (format %s, %d vCPUs, %d/%d queues enabled)\r\n"
		"STAT op=restore fmt=%s dev_bytes=%zu dev_ns=%.0f total_ms=%.1f\r\n",
		vq_format_name(s->fmt), vm->nr_vcpus, blk ? virtio_enabled_queues(&blk->dev) : 0,
		blk ? blk->dev.nqueues : 0, vq_format_name(s->fmt), c.dev_bytes, c.dev_ns,
		ms_since(&s->t_start) - c.timing_ms);
	free(s->data);
	free(s);
}
