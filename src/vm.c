#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/* Same addresses as Firecracker / kvmtool: just below 4 GiB, outside guest RAM. */
#define KVM_TSS_ADDR          0xfffbd000ULL
#define KVM_IDENTITY_MAP_ADDR 0xfffbc000ULL

void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "mini-vmm: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

void die_errno(const char *what)
{
	die("%s: %s", what, strerror(errno));
}

void vm_init(struct vm *vm, uint64_t mem_size, int mem_fd)
{
	memset(vm, 0, sizeof(*vm));

	vm->kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm->kvm_fd < 0)
		die_errno("open /dev/kvm");

	int api = ioctl(vm->kvm_fd, KVM_GET_API_VERSION, 0);
	if (api != KVM_API_VERSION)
		die("KVM_GET_API_VERSION = %d, expected %d", api, KVM_API_VERSION);

	vm->fd = ioctl(vm->kvm_fd, KVM_CREATE_VM, 0);
	if (vm->fd < 0)
		die_errno("KVM_CREATE_VM");

	vm->mem_size = mem_size;
	if (mem_fd < 0) {
		vm->mem = mmap(NULL, mem_size, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	} else {
		/* Copy-on-write view of a snapshot: pages load lazily, the file stays intact. */
		vm->mem = mmap(NULL, mem_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, mem_fd, 0);
	}
	if (vm->mem == MAP_FAILED)
		die_errno("mmap guest memory");

	struct kvm_userspace_memory_region region = {
		.slot = 0,
		.guest_phys_addr = 0,
		.memory_size = mem_size,
		.userspace_addr = (uint64_t)vm->mem,
	};
	if (ioctl(vm->fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
		die_errno("KVM_SET_USER_MEMORY_REGION");

	vm->run_size = ioctl(vm->kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	if (vm->run_size <= 0)
		die_errno("KVM_GET_VCPU_MMAP_SIZE");
}

void vm_start_dirty_log(struct vm *vm)
{
	struct kvm_userspace_memory_region region = {
		.slot = 0,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = 0,
		.memory_size = vm->mem_size,
		.userspace_addr = (uint64_t)vm->mem,
	};
	if (ioctl(vm->fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
		die_errno("KVM_SET_USER_MEMORY_REGION (dirty log)");
	uint64_t pages = vm->mem_size / GUEST_PAGE_SIZE;
	vm->dirty_bitmap = calloc((pages + 63) / 64, sizeof(uint64_t));
}

uint64_t *vm_get_dirty_log(struct vm *vm)
{
	struct kvm_dirty_log log = { .slot = 0, .dirty_bitmap = vm->dirty_bitmap };
	if (ioctl(vm->fd, KVM_GET_DIRTY_LOG, &log) < 0)
		die_errno("KVM_GET_DIRTY_LOG");
	return vm->dirty_bitmap;
}

void vm_create_irqchip(struct vm *vm)
{
	if (ioctl(vm->fd, KVM_SET_TSS_ADDR, KVM_TSS_ADDR) < 0)
		die_errno("KVM_SET_TSS_ADDR");

	uint64_t identity = KVM_IDENTITY_MAP_ADDR;
	if (ioctl(vm->fd, KVM_SET_IDENTITY_MAP_ADDR, &identity) < 0)
		die_errno("KVM_SET_IDENTITY_MAP_ADDR");

	if (ioctl(vm->fd, KVM_CREATE_IRQCHIP, 0) < 0)
		die_errno("KVM_CREATE_IRQCHIP");

	struct kvm_pit_config pit = { .flags = KVM_PIT_SPEAKER_DUMMY };
	if (ioctl(vm->fd, KVM_CREATE_PIT2, &pit) < 0)
		die_errno("KVM_CREATE_PIT2");
}

void vm_irq_line(struct vm *vm, int irq, int level)
{
	struct kvm_irq_level l = { .irq = irq, .level = level };
	if (ioctl(vm->fd, KVM_IRQ_LINE, &l) < 0)
		die_errno("KVM_IRQ_LINE");
}

void vcpu_init(struct vm *vm, struct vcpu *vcpu, int id)
{
	vcpu->id = id;
	vcpu->fd = ioctl(vm->fd, KVM_CREATE_VCPU, id);
	if (vcpu->fd < 0)
		die_errno("KVM_CREATE_VCPU");

	vcpu->run = mmap(NULL, vm->run_size, PROT_READ | PROT_WRITE, MAP_SHARED,
			 vcpu->fd, 0);
	if (vcpu->run == MAP_FAILED)
		die_errno("mmap kvm_run");
}
