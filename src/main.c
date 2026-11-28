#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "acpi.h"
#include "blk.h"
#include "linux.h"
#include "remus.h"
#include "serial.h"
#include "snapshot.h"
#include "vm.h"
#include "x86.h"

#define REAL_MODE_ENTRY  0x1000ULL
#define LONG_MODE_ENTRY  HIMEM_START
#define SMALL_GUEST_MEM  (4ULL << 20)
#define I8042_CMD_PORT   0x64
#define I8042_RESET      0xfe
#define CTRL_A           0x01

#define DEFAULT_CMDLINE \
	"console=ttyS0 earlyprintk=serial,ttyS0,115200 reboot=k panic=1 " \
	"pci=off nomodule i8042.noaux i8042.nomux i8042.nopnp i8042.dumbkbd"

enum mode { MODE_REAL, MODE_LONG, MODE_LINUX };

static struct vm vm;
static struct serial com1;
static struct blk blk;
static bool have_blk;
static struct vm_config cfg;
static const char *snap_dir;
static enum vq_format snap_fmt = VQ_FMT_V1;
static struct termios saved_tio;
static bool tio_saved;

/* Pausing: a vCPU parks once KVM_RUN returns EINTR with immediate_exit set. */
static pthread_t vcpu_tids[MAX_VCPUS];
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static bool pause_req;
static int parked;
/* Serializes whole pause..resume sections (Remus checkpoints vs. Ctrl-A s/c). */
static pthread_mutex_t ckpt_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *remus_sock;
static int remus_interval_ms = 100;

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  mini-vmm real  <guest.bin>     run a real-mode blob at 0x%llx\n"
		"  mini-vmm long  <guest.bin>     run a 64-bit blob at 0x%llx\n"
		"  mini-vmm linux -k <bzImage> [options]\n"
		"      -i <initrd>   initramfs\n"
		"      -c <cmdline>  kernel command line\n"
		"      -m <MiB>      guest RAM (default 512)\n"
		"      -n <vcpus>    number of vCPUs (default 1)\n"
		"      -d <disk>     raw disk image, shown to the guest as virtio-blk /dev/vda\n"
		"      -q <queues>   virtio-blk queues offered (default 16)\n"
		"      -E            offer VIRTIO_RING_F_EVENT_IDX\n"
		"      -S <dir>      snapshot directory (Ctrl-A s / Ctrl-A c)\n"
		"      -F v0|v1|v2   virtqueue state format for snapshots (default v1)\n"
		"      -R <socket>   Remus primary: checkpoint to a backup listening on <socket>\n"
		"      -I <ms>       Remus checkpoint interval (default 100)\n"
		"  mini-vmm restore <dir> [-S <dir>] [-F v0|v1|v2]\n"
		"  mini-vmm backup <socket> <dir> [-S <dir>] [-F v0|v1|v2]\n"
		"      Remus backup: receive checkpoints into <dir>, take over when the primary dies\n"
		"\nConsole keys: Ctrl-A x quit, Ctrl-A s snapshot and quit, Ctrl-A c snapshot and\n"
		"continue, Ctrl-A Ctrl-A send Ctrl-A.\n",
		REAL_MODE_ENTRY, LONG_MODE_ENTRY);
	exit(2);
}

static void load_blob(const char *path, uint64_t addr)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		die_errno(path);
	size_t n = fread(gpa(&vm, addr), 1, vm.mem_size - addr, f);
	if (n == 0)
		die("%s: empty", path);
	fclose(f);
}

static void restore_tty(void)
{
	if (tio_saved)
		tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
}

static void raw_tty(void)
{
	if (!isatty(STDIN_FILENO))
		return;
	tcgetattr(STDIN_FILENO, &saved_tio);
	tio_saved = true;
	atexit(restore_tty);
	struct termios tio = saved_tio;
	cfmakeraw(&tio);
	tcsetattr(STDIN_FILENO, TCSANOW, &tio);
}

/* ---- pause / resume ---- */

static void kick_handler(int sig)
{
	(void)sig; /* only here to make KVM_RUN return EINTR */
}

static void pause_vm(void)
{
	pthread_mutex_lock(&pause_lock);
	pause_req = true;
	for (int i = 0; i < vm.nr_vcpus; i++)
		vm.vcpus[i].run->immediate_exit = 1;
	pthread_mutex_unlock(&pause_lock);

	for (int i = 0; i < vm.nr_vcpus; i++)
		pthread_kill(vcpu_tids[i], SIGUSR1);

	pthread_mutex_lock(&pause_lock);
	while (parked < vm.nr_vcpus)
		pthread_cond_wait(&pause_cond, &pause_lock);
	pthread_mutex_unlock(&pause_lock);
}

static void resume_vm(void)
{
	pthread_mutex_lock(&pause_lock);
	pause_req = false;
	for (int i = 0; i < vm.nr_vcpus; i++)
		vm.vcpus[i].run->immediate_exit = 0;
	pthread_cond_broadcast(&pause_cond);
	pthread_mutex_unlock(&pause_lock);
}

static void park(void)
{
	pthread_mutex_lock(&pause_lock);
	parked++;
	pthread_cond_broadcast(&pause_cond);
	while (pause_req)
		pthread_cond_wait(&pause_cond, &pause_lock);
	parked--;
	pthread_mutex_unlock(&pause_lock);
}

static void take_snapshot(bool quit)
{
	if (!snap_dir) {
		fprintf(stderr, "\r\nmini-vmm: no snapshot directory, start with -S <dir>\r\n");
		return;
	}
	pthread_mutex_lock(&ckpt_lock);
	pause_vm();
	bool ok = snapshot_save(snap_dir, &cfg, &vm, &com1, have_blk ? &blk : NULL, snap_fmt);
	if (quit && ok)
		exit(0);
	resume_vm();
	pthread_mutex_unlock(&ckpt_lock);
}

/* ---- Remus hooks ---- */

static void remus_pause(void)
{
	pthread_mutex_lock(&ckpt_lock);
	pause_vm();
}

static void remus_resume(void)
{
	resume_vm();
	pthread_mutex_unlock(&ckpt_lock);
}

static bool remus_vmstate(struct sbuf *b)
{
	struct vmstate_sizes sz;
	return snapshot_vmstate(b, &cfg, &vm, &com1, have_blk ? &blk : NULL, snap_fmt, &sz);
}

static const struct remus_hooks remus_hooks = {
	.pause = remus_pause,
	.resume = remus_resume,
	.vmstate = remus_vmstate,
};

/* ---- console ---- */

/* Feeds host stdin into the guest UART and handles the Ctrl-A escape keys. */
static void *stdin_thread(void *arg)
{
	(void)arg;
	bool escape = false;
	uint8_t buf[64];

	for (;;) {
		ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
		if (n == 0)
			return NULL; /* EOF: keep the VM running, just stop feeding input */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		for (ssize_t i = 0; i < n; i++) {
			uint8_t c = buf[i];
			if (escape) {
				escape = false;
				if (c == 'x') {
					fprintf(stderr, "\r\nmini-vmm: quit\r\n");
					exit(0);
				}
				if (c == 's' || c == 'c') {
					take_snapshot(c == 's');
					continue;
				}
				if (c == 'd') {
					if (have_blk)
						virtio_dump(&blk.dev);
					continue;
				}
				if (c != CTRL_A)
					continue;
			} else if (c == CTRL_A) {
				escape = true;
				continue;
			}
			while (serial_rx_push(&com1, &c, 1) == 0)
				usleep(1000); /* guest FIFO full: wait for it to drain */
		}
	}
}

/* ---- exits ---- */

static void handle_pio(uint16_t port, uint8_t *data, int size, bool is_write)
{
	if (port >= COM1_BASE && port < COM1_BASE + 8 && size == 1) {
		serial_pio(&com1, port - COM1_BASE, data, is_write);
		return;
	}
	if (port == I8042_CMD_PORT && is_write && *data == I8042_RESET) {
		fprintf(stderr, "\r\nmini-vmm: guest requested reset, exiting\r\n");
		exit(0);
	}
	/* Nothing else is emulated: reads float high, writes are dropped. */
	if (!is_write)
		memset(data, 0xff, size);
}

static void handle_mmio(uint64_t addr, uint8_t *data, uint32_t len, bool is_write)
{
	if (have_blk && addr >= blk.dev.base && addr < blk.dev.base + VIRTIO_MMIO_SIZE) {
		virtio_mmio_access(&blk.dev, addr - blk.dev.base, data, len, is_write);
		return;
	}
	if (!is_write)
		memset(data, 0xff, len);
}

/* Returns when the guest halts (real/long mode blobs) or shuts down. */
static void run_loop(struct vcpu *vcpu, enum mode mode)
{
	struct kvm_run *run = vcpu->run;

	for (;;) {
		if (ioctl(vcpu->fd, KVM_RUN, 0) < 0) {
			if (errno == EINTR || errno == EAGAIN) {
				/* Pending I/O has been completed by this KVM_RUN: safe to park. */
				if (run->immediate_exit)
					park();
				continue;
			}
			die("KVM_RUN on vCPU %d: %s", vcpu->id, strerror(errno));
		}

		switch (run->exit_reason) {
		case KVM_EXIT_IO: {
			uint8_t *data = (uint8_t *)run + run->io.data_offset;
			for (uint32_t i = 0; i < run->io.count; i++)
				handle_pio(run->io.port, data + i * run->io.size, run->io.size,
					   run->io.direction == KVM_EXIT_IO_OUT);
			break;
		}
		case KVM_EXIT_MMIO:
			handle_mmio(run->mmio.phys_addr, run->mmio.data, run->mmio.len,
				    run->mmio.is_write);
			break;
		case KVM_EXIT_HLT:
			fprintf(stderr, "mini-vmm: guest halted\n");
			if (mode != MODE_LINUX) {
				struct kvm_sregs s;
				ioctl(vcpu->fd, KVM_GET_SREGS, &s);
				fprintf(stderr, "mini-vmm: cr0=%#llx efer=%#llx cs.l=%d -> %s\n",
					s.cr0, s.efer, s.cs.l,
					(s.efer & (1 << 10)) && s.cs.l ? "64-bit long mode" :
					(s.cr0 & 1) ? "protected mode" : "real mode");
			}
			return;
		case KVM_EXIT_SHUTDOWN:
			fprintf(stderr, "\r\nmini-vmm: guest shutdown (triple fault or reset)\r\n");
			x86_dump_regs(vcpu);
			return;
		case KVM_EXIT_FAIL_ENTRY:
			die("KVM_EXIT_FAIL_ENTRY: reason 0x%llx",
			    (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
		case KVM_EXIT_INTERNAL_ERROR:
			fprintf(stderr, "mini-vmm: KVM_EXIT_INTERNAL_ERROR suberror %u\n",
				run->internal.suberror);
			x86_dump_regs(vcpu);
			exit(1);
		case KVM_EXIT_SYSTEM_EVENT:
			fprintf(stderr, "\r\nmini-vmm: system event %u, exiting\r\n",
				run->system_event.type);
			return;
		default:
			fprintf(stderr, "mini-vmm: unhandled exit reason %u\n", run->exit_reason);
			x86_dump_regs(vcpu);
			exit(1);
		}
	}
}

/* Linux mode: any vCPU seeing shutdown/reset ends the whole VM. */
static void *vcpu_thread(void *arg)
{
	run_loop(arg, MODE_LINUX);
	exit(0);
}

/* ---- machine setup ---- */

/* VM, irqchip, vCPUs (with CPUID and LINT0/1), UART and optional virtio-blk. */
static void build_machine(int mem_fd)
{
	vm_init(&vm, cfg.mem_size, mem_fd);
	vm_create_irqchip(&vm);
	/*
	 * APs start in wait-for-SIPI state (the in-kernel LAPIC handles INIT/SIPI),
	 * so only the boot CPU gets registers; every vCPU gets CPUID and LINT0/LINT1.
	 */
	for (int i = 0; i < cfg.nr_vcpus; i++) {
		vcpu_init(&vm, &vm.vcpus[i], i);
		x86_setup_cpuid(&vm, &vm.vcpus[i]);
		x86_setup_lapic(&vm.vcpus[i]);
	}
	vm.nr_vcpus = cfg.nr_vcpus;
	serial_init(&com1, &vm, COM1_IRQ, STDOUT_FILENO);
	if (cfg.disk[0]) {
		blk_init(&blk, &vm, cfg.disk, cfg.num_queues, cfg.event_idx);
		have_blk = true;
	}
}

static void start_vm(void)
{
	struct sigaction sa = { .sa_handler = kick_handler }; /* no SA_RESTART */
	sigaction(SIGUSR1, &sa, NULL);

	raw_tty();
	pthread_t tid;
	pthread_create(&tid, NULL, stdin_thread, NULL);
	vcpu_tids[0] = pthread_self();
	for (int i = 1; i < vm.nr_vcpus; i++)
		pthread_create(&vcpu_tids[i], NULL, vcpu_thread, &vm.vcpus[i]);
	if (remus_sock)
		remus_start_primary(&vm, &com1, remus_sock, remus_interval_ms, &remus_hooks);
	vcpu_thread(&vm.vcpus[0]);
}

static void parse_snapshot_opt(int opt, const char *arg)
{
	if (opt == 'S') {
		snap_dir = arg;
	} else {
		int f = vq_format_parse(arg);
		if (f < 0)
			die("-F must be v0, v1 or v2");
		snap_fmt = f;
	}
}

static int boot_linux(int argc, char **argv)
{
	const char *kernel = NULL, *initrd = NULL, *cmdline = DEFAULT_CMDLINE;
	uint64_t mem_mib = 512;
	int opt;

	cfg.nr_vcpus = 1;
	cfg.num_queues = 16;
	optind = 2;
	while ((opt = getopt(argc, argv, "k:i:c:m:n:d:q:ES:F:R:I:")) != -1) {
		switch (opt) {
		case 'k': kernel = optarg; break;
		case 'i': initrd = optarg; break;
		case 'c': cmdline = optarg; break;
		case 'm': mem_mib = strtoull(optarg, NULL, 0); break;
		case 'n': cfg.nr_vcpus = atoi(optarg); break;
		case 'd': {
			char abs[PATH_MAX];
			if (!realpath(optarg, abs))
				die_errno(optarg);
			if (strlen(abs) >= sizeof(cfg.disk))
				die("%s: path too long", abs);
			strcpy(cfg.disk, abs);
			break;
		}
		case 'q': cfg.num_queues = atoi(optarg); break;
		case 'E': cfg.event_idx = true; break;
		case 'S': case 'F': parse_snapshot_opt(opt, optarg); break;
		case 'R': remus_sock = optarg; break;
		case 'I': remus_interval_ms = atoi(optarg); break;
		default: usage();
		}
	}
	if (!kernel)
		usage();
	if (remus_sock && cfg.disk[0])
		die("-R with -d is not supported: disk writes and virtio DMA are not replicated");
	if (remus_interval_ms < 1)
		die("-I must be at least 1 ms");
	if (cfg.nr_vcpus < 1 || cfg.nr_vcpus > MAX_VCPUS)
		die("-n must be between 1 and %d", MAX_VCPUS);
	if (cfg.num_queues < 1 || cfg.num_queues > QEMU_VIRTIO_QUEUE_MAX)
		die("-q must be between 1 and %d", QEMU_VIRTIO_QUEUE_MAX);
	cfg.mem_size = mem_mib << 20;

	build_machine(-1);

	char full_cmdline[4096];
	snprintf(full_cmdline, sizeof(full_cmdline), "%s tsc_early_khz=%u", cmdline,
		 x86_tsc_khz(&vm.vcpus[0]));

	struct acpi_mmio_dev mmio = { BLK_MMIO_BASE, VIRTIO_MMIO_SIZE, BLK_IRQ };
	uint64_t rsdp = acpi_build(&vm, cfg.nr_vcpus, &mmio, have_blk ? 1 : 0);
	uint64_t entry = linux_load(&vm, kernel, initrd, full_cmdline, rsdp);
	x86_setup_long_mode(&vm, &vm.vcpus[0], entry, BOOT_PARAMS_ADDR);

	start_vm();
	return 0;
}

static void parse_restore_opts(int argc, char **argv, int first)
{
	int opt;
	optind = first;
	while ((opt = getopt(argc, argv, "S:F:")) != -1) {
		if (opt != 'S' && opt != 'F')
			usage();
		parse_snapshot_opt(opt, optarg);
	}
}

static void restore_from(const char *dir)
{
	int mem_fd;
	struct snapshot *s = snapshot_open(dir, &cfg, &mem_fd);
	build_machine(mem_fd);
	snapshot_apply(s, &vm, &com1, have_blk ? &blk : NULL);
	start_vm();
}

static int restore(int argc, char **argv)
{
	if (argc < 3)
		usage();
	parse_restore_opts(argc, argv, 3);
	restore_from(argv[2]);
	return 0;
}

static int backup(int argc, char **argv)
{
	if (argc < 4)
		usage();
	parse_restore_opts(argc, argv, 4);
	remus_run_backup(argv[2], argv[3]);
	restore_from(argv[3]);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	setvbuf(stderr, NULL, _IONBF, 0);

	if (!strcmp(argv[1], "linux"))
		return boot_linux(argc, argv);
	if (!strcmp(argv[1], "restore"))
		return restore(argc, argv);
	if (!strcmp(argv[1], "backup"))
		return backup(argc, argv);

	enum mode mode;
	if (!strcmp(argv[1], "real"))
		mode = MODE_REAL;
	else if (!strcmp(argv[1], "long"))
		mode = MODE_LONG;
	else
		usage();
	if (argc != 3)
		usage();

	struct vcpu *vcpu = &vm.vcpus[0];
	vm_init(&vm, SMALL_GUEST_MEM, -1);
	vcpu_init(&vm, vcpu, 0);
	vm.nr_vcpus = 1;
	serial_init(&com1, NULL, 0, STDOUT_FILENO);
	if (mode == MODE_REAL) {
		load_blob(argv[2], REAL_MODE_ENTRY);
		x86_setup_real_mode(vcpu, REAL_MODE_ENTRY);
	} else {
		/* KVM validates EFER.LME / CR4.PAE against guest CPUID, so set it first. */
		x86_setup_cpuid(&vm, vcpu);
		load_blob(argv[2], LONG_MODE_ENTRY);
		x86_setup_long_mode(&vm, vcpu, LONG_MODE_ENTRY, 0);
	}
	run_loop(vcpu, mode);
	return 0;
}
