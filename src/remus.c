#include "remus.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum msg_type {
	MSG_FULL_MEM = 1, /* payload: all of guest RAM */
	MSG_PAGES = 2,    /* payload: { u64 gpa, 4 KiB page }* */
	MSG_VMSTATE = 3,  /* payload: vmstate.bin contents */
	MSG_COMMIT = 4,   /* payload: u64 epoch; backup replies with the same u64 */
};

struct msg_hdr {
	uint32_t type;
	uint32_t pad;
	uint64_t len;
};

#define STATS_EVERY 50

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* Works for sockets and files; SIGPIPE is ignored so a dead peer is just an error. */
static bool write_all(int fd, const void *p, size_t n)
{
	const uint8_t *q = p;
	while (n) {
		ssize_t w = write(fd, q, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return false;
		q += w;
		n -= w;
	}
	return true;
}

static bool read_all(int fd, void *p, size_t n)
{
	uint8_t *q = p;
	while (n) {
		ssize_t r = read(fd, q, n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return false;
		q += r;
		n -= r;
	}
	return true;
}

static bool send_msg(int fd, uint32_t type, const void *p, uint64_t len)
{
	struct msg_hdr h = { .type = type, .len = len };
	return write_all(fd, &h, sizeof(h)) && write_all(fd, p, len);
}

static struct sockaddr_un sock_addr(const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (strlen(path) >= sizeof(a.sun_path))
		die("%s: socket path too long", path);
	strcpy(a.sun_path, path);
	return a;
}

/* ---- primary ---- */

struct primary {
	struct vm *vm;
	struct serial *com1;
	const char *sock;
	int interval_ms;
	struct remus_hooks h;
};

struct stats {
	uint64_t epochs;
	double pause_sum, pause_max;  /* ms the guest was stopped */
	double rtt_sum;               /* ms from resume to backup ack */
	double delay_sum, delay_max;  /* ms output was held */
	uint64_t delay_n;
	uint64_t pages_sum, bytes_sum, vmstate_sum;
};

static void print_stats(struct stats *s, int interval_ms)
{
	if (!s->epochs)
		return;
	double n = s->epochs;
	fprintf(stderr,
		"\r\nRSTAT epochs=%llu interval_ms=%d pause_ms_avg=%.2f pause_ms_max=%.2f "
		"dirty_pages_avg=%.1f bytes_avg=%.0f vmstate_bytes=%.0f ack_ms_avg=%.2f "
		"out_delay_ms_avg=%.1f out_delay_ms_max=%.1f\r\n",
		(unsigned long long)s->epochs, interval_ms, s->pause_sum / n, s->pause_max,
		s->pages_sum / n, s->bytes_sum / n, s->vmstate_sum / n, s->rtt_sum / n,
		s->delay_n ? s->delay_sum / s->delay_n : 0, s->delay_max);
	memset(s, 0, sizeof(*s));
}

static int connect_backup(const char *path)
{
	struct sockaddr_un a = sock_addr(path);
	for (int i = 0; i < 100; i++) {
		int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
			return fd;
		close(fd);
		usleep(100 * 1000);
	}
	die("remus: cannot connect to backup at %s", path);
}

/* Append every page set in the dirty bitmap as { gpa, page }. */
static uint64_t collect_dirty(struct vm *vm, struct sbuf *b)
{
	uint64_t *bm = vm_get_dirty_log(vm);
	uint64_t words = (vm->mem_size / GUEST_PAGE_SIZE + 63) / 64, n = 0;
	for (uint64_t w = 0; w < words; w++) {
		uint64_t bits = bm[w];
		while (bits) {
			int bit = __builtin_ctzll(bits);
			bits &= bits - 1;
			uint64_t addr = (w * 64 + bit) * GUEST_PAGE_SIZE;
			sb_u64(b, addr);
			sb_put(b, gpa(vm, addr), GUEST_PAGE_SIZE);
			n++;
		}
	}
	return n;
}

static void release_output(struct sbuf *out, double since, struct stats *st)
{
	if (!out->len)
		return;
	if (write(STDOUT_FILENO, out->p, out->len) < 0) {
		/* stdout gone: nothing to do */
	}
	double d = now_ms() - since;
	st->delay_sum += d;
	st->delay_n++;
	if (d > st->delay_max)
		st->delay_max = d;
}

static void *primary_thread(void *arg)
{
	struct primary *p = arg;
	struct vm *vm = p->vm;
	struct sbuf pages = { 0 }, state = { 0 }, out = { 0 };
	struct stats st = { 0 };
	int fd = connect_backup(p->sock);
	uint64_t ack;

	/* Epoch 0: full copy, sent while the guest is stopped. */
	p->h.pause();
	double t0 = now_ms();
	vm_start_dirty_log(vm);
	serial_hold_output(p->com1);
	p->h.vmstate(&state);
	bool ok = send_msg(fd, MSG_FULL_MEM, vm->mem, vm->mem_size) &&
		  send_msg(fd, MSG_VMSTATE, state.p, state.len);
	p->h.resume();
	uint64_t epoch = 0;
	ok = ok && send_msg(fd, MSG_COMMIT, &epoch, 8) && read_all(fd, &ack, 8);
	if (!ok)
		die("remus: backup lost during the initial copy");
	fprintf(stderr, "\r\nmini-vmm: remus: initial copy of %llu MiB took %.0f ms, "
		"checkpointing every %d ms\r\n",
		(unsigned long long)(vm->mem_size >> 20), now_ms() - t0, p->interval_ms);

	double next = now_ms();
	for (epoch = 1;; epoch++) {
		next += p->interval_ms;
		double wait = next - now_ms();
		if (wait > 0)
			usleep(wait * 1000);

		pages.len = state.len = out.len = 0;
		double tp = now_ms();
		p->h.pause();
		uint64_t ndirty = collect_dirty(vm, &pages);
		p->h.vmstate(&state);
		double since = serial_take_held(p->com1, &out);
		p->h.resume();
		double tr = now_ms();

		/* Guest runs speculatively while the checkpoint is shipped. */
		ok = send_msg(fd, MSG_PAGES, pages.p, pages.len) &&
		     send_msg(fd, MSG_VMSTATE, state.p, state.len) &&
		     send_msg(fd, MSG_COMMIT, &epoch, 8) && read_all(fd, &ack, 8) && ack == epoch;
		if (!ok) {
			fprintf(stderr, "\r\nmini-vmm: remus: backup lost, running unprotected\r\n");
			release_output(&out, since, &st);
			serial_unhold(p->com1);
			return NULL;
		}
		release_output(&out, since, &st);

		double pause = tr - tp;
		st.epochs++;
		st.pause_sum += pause;
		if (pause > st.pause_max)
			st.pause_max = pause;
		st.rtt_sum += now_ms() - tr;
		st.pages_sum += ndirty;
		st.bytes_sum += pages.len + state.len;
		st.vmstate_sum += state.len;
		if (st.epochs == STATS_EVERY)
			print_stats(&st, p->interval_ms);
	}
}

void remus_start_primary(struct vm *vm, struct serial *com1, const char *sock,
			 int interval_ms, const struct remus_hooks *h)
{
	struct primary *p = calloc(1, sizeof(*p));
	*p = (struct primary){ vm, com1, sock, interval_ms, *h };
	signal(SIGPIPE, SIG_IGN);
	pthread_t tid;
	pthread_create(&tid, NULL, primary_thread, p);
}

/* ---- backup ---- */

static bool write_file_atomic(const char *dir, const char *name, const void *p, size_t n)
{
	char tmp[PATH_MAX], path[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s/%s.tmp", dir, name);
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return false;
	bool ok = write_all(fd, p, n);
	close(fd);
	return ok && rename(tmp, path) == 0;
}

uint64_t remus_run_backup(const char *sock, const char *dir)
{
	if (mkdir(dir, 0755) < 0 && errno != EEXIST)
		die_errno(dir);
	signal(SIGPIPE, SIG_IGN);

	struct sockaddr_un a = sock_addr(sock);
	unlink(sock);
	int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 1) < 0)
		die_errno(sock);
	fprintf(stderr, "mini-vmm: backup waiting for the primary on %s\n", sock);
	int fd = accept(ls, NULL, NULL);
	if (fd < 0)
		die_errno("accept");
	close(ls);
	unlink(sock);

	uint8_t *mem = NULL;
	uint64_t mem_size = 0, committed = 0, last_epoch = 0;
	struct sbuf pages = { 0 }, state = { 0 };

	for (;;) {
		struct msg_hdr h;
		if (!read_all(fd, &h, sizeof(h)))
			break;

		if (h.type == MSG_FULL_MEM) {
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "%s/mem.bin", dir);
			int mfd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
			if (mfd < 0 || ftruncate(mfd, h.len) < 0)
				die_errno(path);
			mem = mmap(NULL, h.len, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
			if (mem == MAP_FAILED)
				die_errno("mmap backup memory");
			close(mfd);
			mem_size = h.len;
			if (!read_all(fd, mem, h.len))
				break;
			continue;
		}

		struct sbuf *dst = h.type == MSG_PAGES ? &pages : h.type == MSG_VMSTATE ? &state : NULL;
		if (dst) {
			/* Staged only: applied when the matching COMMIT arrives. */
			dst->len = 0;
			if (h.len > dst->cap) {
				dst->p = realloc(dst->p, h.len);
				dst->cap = h.len;
			}
			if (!read_all(fd, dst->p, h.len))
				break;
			dst->len = h.len;
			continue;
		}

		if (h.type != MSG_COMMIT || h.len != 8)
			die("remus: unexpected message %u", h.type);
		uint64_t epoch;
		if (!read_all(fd, &epoch, 8))
			break;
		if (!mem)
			die("remus: commit before the initial copy");
		for (size_t off = 0; off + 8 + GUEST_PAGE_SIZE <= pages.len;
		     off += 8 + GUEST_PAGE_SIZE) {
			uint64_t addr;
			memcpy(&addr, pages.p + off, 8);
			if (addr + GUEST_PAGE_SIZE > mem_size)
				die("remus: page %#llx outside RAM", (unsigned long long)addr);
			memcpy(mem + addr, pages.p + off + 8, GUEST_PAGE_SIZE);
		}
		if (!write_file_atomic(dir, "vmstate.bin", state.p, state.len))
			die("remus: cannot write %s/vmstate.bin", dir);
		pages.len = 0;
		committed++;
		last_epoch = epoch;
		if (!write_all(fd, &epoch, 8))
			break;
	}

	close(fd);
	if (!committed)
		die("remus: primary went away before the first checkpoint");
	munmap(mem, mem_size); /* MAP_SHARED: the page cache already has every write */
	fprintf(stderr, "\r\nmini-vmm: primary lost after %llu checkpoints, "
		"taking over from epoch %llu\r\n",
		(unsigned long long)committed, (unsigned long long)last_epoch);
	free(pages.p);
	free(state.p);
	return committed;
}
