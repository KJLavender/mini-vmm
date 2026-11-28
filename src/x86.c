#include "x86.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#define CR0_PE (1ULL << 0)
#define CR0_ET (1ULL << 4)
#define CR0_NE (1ULL << 5)
#define CR0_PG (1ULL << 31)
#define CR4_PAE (1ULL << 5)
#define EFER_LME (1ULL << 8)
#define EFER_LMA (1ULL << 10)

#define PTE_P  (1ULL << 0)
#define PTE_RW (1ULL << 1)
#define PTE_PS (1ULL << 7)

#define CPUID1_ECX_TSC_DEADLINE (1U << 24)
#define CPUID1_ECX_HYPERVISOR   (1U << 31)

#define APIC_LVT0 0x350
#define APIC_LVT1 0x360
#define APIC_MODE_NMI    0x4
#define APIC_MODE_EXTINT 0x7

void x86_setup_real_mode(struct vcpu *vcpu, uint64_t rip)
{
	struct kvm_sregs sregs;
	if (ioctl(vcpu->fd, KVM_GET_SREGS, &sregs) < 0)
		die_errno("KVM_GET_SREGS");
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	sregs.ds = sregs.es = sregs.ss = sregs.cs;
	sregs.ds.type = sregs.es.type = sregs.ss.type = 0x3; /* data, read/write, accessed */
	if (ioctl(vcpu->fd, KVM_SET_SREGS, &sregs) < 0)
		die_errno("KVM_SET_SREGS");

	struct kvm_regs regs = { .rflags = 2, .rip = rip, .rsp = 0xfff0 };
	if (ioctl(vcpu->fd, KVM_SET_REGS, &regs) < 0)
		die_errno("KVM_SET_REGS");
}

/* Decode a GDT descriptor into the kvm_segment KVM wants. */
static struct kvm_segment seg_from_gdt(uint64_t desc, uint16_t selector)
{
	struct kvm_segment s = {
		.base = ((desc >> 16) & 0xffffff) | (((desc >> 56) & 0xff) << 24),
		.limit = (desc & 0xffff) | (((desc >> 48) & 0xf) << 16),
		.selector = selector,
		.type = (desc >> 40) & 0xf,
		.present = (desc >> 47) & 1,
		.dpl = (desc >> 45) & 3,
		.db = (desc >> 54) & 1,
		.s = (desc >> 44) & 1,
		.l = (desc >> 53) & 1,
		.g = (desc >> 55) & 1,
	};
	if (s.g)
		s.limit = (s.limit << 12) | 0xfff;
	return s;
}

static void write_page_tables(struct vm *vm)
{
	uint64_t *pml4 = gpa(vm, PML4_ADDR);
	uint64_t *pdpt = gpa(vm, PDPT_ADDR);
	uint64_t *pd = gpa(vm, PD_ADDR);

	memset(pml4, 0, 4096);
	memset(pdpt, 0, 4096);
	pml4[0] = PDPT_ADDR | PTE_P | PTE_RW;

	/* 4 PDs x 512 entries x 2 MiB = identity map of the first 4 GiB. */
	for (int i = 0; i < 4; i++) {
		pdpt[i] = (PD_ADDR + i * 4096ULL) | PTE_P | PTE_RW;
		for (int j = 0; j < 512; j++)
			pd[i * 512 + j] = ((uint64_t)(i * 512 + j) << 21) | PTE_P | PTE_RW | PTE_PS;
	}
}

void x86_setup_long_mode(struct vm *vm, struct vcpu *vcpu, uint64_t rip, uint64_t rsi)
{
	uint64_t gdt[] = {
		0,                     /* null */
		0,                     /* unused, keeps CS at 0x10 */
		0x00af9b000000ffffULL, /* 0x10: 64-bit code, DPL0, G, L */
		0x00cf93000000ffffULL, /* 0x18: 4 GiB flat data, DPL0, G, D/B */
	};
	memcpy(gpa(vm, BOOT_GDT_ADDR), gdt, sizeof(gdt));
	write_page_tables(vm);

	struct kvm_sregs sregs;
	if (ioctl(vcpu->fd, KVM_GET_SREGS, &sregs) < 0)
		die_errno("KVM_GET_SREGS");

	sregs.gdt.base = BOOT_GDT_ADDR;
	sregs.gdt.limit = sizeof(gdt) - 1;
	sregs.cs = seg_from_gdt(gdt[BOOT_CS / 8], BOOT_CS);
	sregs.ds = seg_from_gdt(gdt[BOOT_DS / 8], BOOT_DS);
	sregs.es = sregs.fs = sregs.gs = sregs.ss = sregs.ds;

	sregs.cr3 = PML4_ADDR;
	sregs.cr4 = CR4_PAE;
	sregs.cr0 = CR0_PE | CR0_ET | CR0_NE | CR0_PG;
	sregs.efer = EFER_LME | EFER_LMA;

	if (ioctl(vcpu->fd, KVM_SET_SREGS, &sregs) < 0)
		die_errno("KVM_SET_SREGS");

	struct kvm_regs regs = {
		.rflags = 2,
		.rip = rip,
		.rsp = BOOT_STACK_TOP,
		.rbp = BOOT_STACK_TOP,
		.rsi = rsi,
	};
	if (ioctl(vcpu->fd, KVM_SET_REGS, &regs) < 0)
		die_errno("KVM_SET_REGS");
}

void x86_setup_cpuid(struct vm *vm, struct vcpu *vcpu)
{
	int nent = 64;
	struct kvm_cpuid2 *cpuid;

	for (;;) {
		cpuid = calloc(1, sizeof(*cpuid) + nent * sizeof(struct kvm_cpuid_entry2));
		cpuid->nent = nent;
		if (ioctl(vm->kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid) == 0)
			break;
		if (errno != E2BIG)
			die_errno("KVM_GET_SUPPORTED_CPUID");
		free(cpuid);
		nent *= 2;
	}

	/* The in-kernel LAPIC emulates the TSC-deadline timer but KVM doesn't advertise it. */
	bool tsc_deadline = ioctl(vm->kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_TSC_DEADLINE_TIMER) > 0;

	for (unsigned i = 0; i < cpuid->nent; i++) {
		struct kvm_cpuid_entry2 *e = &cpuid->entries[i];
		switch (e->function) {
		case 1:
			/* Initial APIC ID lives in EBX[31:24]. */
			e->ebx = (e->ebx & 0x00ffffff) | ((uint32_t)vcpu->id << 24);
			e->ecx |= CPUID1_ECX_HYPERVISOR;
			if (tsc_deadline)
				e->ecx |= CPUID1_ECX_TSC_DEADLINE;
			break;
		case 0xb:
		case 0x1f:
			/* x2APIC ID. */
			e->edx = vcpu->id;
			break;
		case 0x8000001e:
			/* AMD extended APIC ID, used for topology on AMD hosts. */
			e->eax = vcpu->id;
			break;
		}
	}

	if (ioctl(vcpu->fd, KVM_SET_CPUID2, cpuid) < 0)
		die_errno("KVM_SET_CPUID2");
	free(cpuid);
}

uint32_t x86_tsc_khz(struct vcpu *vcpu)
{
	int khz = ioctl(vcpu->fd, KVM_GET_TSC_KHZ, 0);
	if (khz <= 0)
		die_errno("KVM_GET_TSC_KHZ");
	return khz;
}

static void lapic_set_mode(struct kvm_lapic_state *l, int reg, uint32_t mode)
{
	uint32_t *v = (uint32_t *)&l->regs[reg];
	*v = (*v & ~0x700U) | (mode << 8);
}

void x86_setup_lapic(struct vcpu *vcpu)
{
	struct kvm_lapic_state lapic;
	if (ioctl(vcpu->fd, KVM_GET_LAPIC, &lapic) < 0)
		die_errno("KVM_GET_LAPIC");
	/* Virtual wire mode: legacy PIC interrupts come in through LINT0. */
	lapic_set_mode(&lapic, APIC_LVT0, APIC_MODE_EXTINT);
	lapic_set_mode(&lapic, APIC_LVT1, APIC_MODE_NMI);
	if (ioctl(vcpu->fd, KVM_SET_LAPIC, &lapic) < 0)
		die_errno("KVM_SET_LAPIC");
}

void x86_dump_regs(struct vcpu *vcpu)
{
	struct kvm_regs r;
	struct kvm_sregs s;
	if (ioctl(vcpu->fd, KVM_GET_REGS, &r) < 0 || ioctl(vcpu->fd, KVM_GET_SREGS, &s) < 0) {
		fprintf(stderr, "  (could not read registers)\n");
		return;
	}
	fprintf(stderr,
		"  rip=%016llx rsp=%016llx rflags=%016llx\n"
		"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n"
		"  rsi=%016llx rdi=%016llx\n"
		"  cr0=%016llx cr3=%016llx cr4=%016llx efer=%016llx\n"
		"  cs: sel=%04x base=%llx l=%d db=%d\n",
		r.rip, r.rsp, r.rflags, r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi,
		s.cr0, s.cr3, s.cr4, s.efer, s.cs.selector, s.cs.base, s.cs.l, s.cs.db);
}
