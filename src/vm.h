#pragma once
#include <stddef.h>
#include <stdint.h>
#include <linux/kvm.h>

struct vcpu {
	int id;
	int fd;
	struct kvm_run *run;
};

#define MAX_VCPUS 16

struct vm {
	int kvm_fd;
	int fd;
	uint8_t *mem;
	uint64_t mem_size;
	int run_size;
	int nr_vcpus;
	struct vcpu vcpus[MAX_VCPUS]; /* vcpus[0] is the boot CPU */
	uint64_t *dirty_bitmap;       /* one bit per 4 KiB page, while dirty logging is on */
};

#define GUEST_PAGE_SIZE 4096ULL

void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void die_errno(const char *what) __attribute__((noreturn));

/* mem_fd < 0: anonymous RAM; otherwise map that file (snapshot restore). */
void vm_init(struct vm *vm, uint64_t mem_size, int mem_fd);
/* TSS, identity map, in-kernel PIC/IOAPIC/LAPIC and PIT. Must run before vcpu_init. */
void vm_create_irqchip(struct vm *vm);
void vm_irq_line(struct vm *vm, int irq, int level);
void vcpu_init(struct vm *vm, struct vcpu *vcpu, int id);

/*
 * Dirty page tracking (KVM_MEM_LOG_DIRTY_PAGES). Only guest/KVM writes are tracked:
 * writes the VMM itself makes into guest RAM (e.g. virtio-blk reads) are not.
 */
void vm_start_dirty_log(struct vm *vm);
/* Pages written since the previous call; KVM write-protects them again. */
uint64_t *vm_get_dirty_log(struct vm *vm);

static inline void *gpa(struct vm *vm, uint64_t addr)
{
	return vm->mem + addr;
}
