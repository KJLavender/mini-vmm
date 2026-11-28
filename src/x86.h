#pragma once
#include "vm.h"

/*
 * Low-memory layout used by long mode setup and the Linux loader.
 *
 *   0x00500  GDT
 *   0x07000  boot_params (zero page)
 *   0x08ff0  initial stack top
 *   0x09000  PML4
 *   0x0a000  PDPT
 *   0x0b000  4 x PD (identity maps 4 GiB with 2 MiB pages)
 *   0x20000  kernel cmdline
 *   0x100000 long mode test guest / start of high RAM
 */
#define BOOT_GDT_ADDR    0x500ULL
#define BOOT_PARAMS_ADDR 0x7000ULL
#define BOOT_STACK_TOP   0x8ff0ULL
#define PML4_ADDR        0x9000ULL
#define PDPT_ADDR        0xa000ULL
#define PD_ADDR          0xb000ULL
#define CMDLINE_ADDR     0x20000ULL
#define CMDLINE_MAX      0x10000ULL
#define HIMEM_START      0x100000ULL

/* Selectors required by the Linux 64-bit boot protocol (__BOOT_CS / __BOOT_DS). */
#define BOOT_CS 0x10
#define BOOT_DS 0x18

/* Real mode: flat CS/DS = 0, start executing at rip. */
void x86_setup_real_mode(struct vcpu *vcpu, uint64_t rip);

/* Build GDT + identity page tables in guest memory and switch the vCPU to long mode. */
void x86_setup_long_mode(struct vm *vm, struct vcpu *vcpu, uint64_t rip, uint64_t rsi);

/* CPUID from KVM_GET_SUPPORTED_CPUID, LAPIC LINT0=ExtINT / LINT1=NMI. */
void x86_setup_cpuid(struct vm *vm, struct vcpu *vcpu);
void x86_setup_lapic(struct vcpu *vcpu);

/*
 * Guest TSC frequency. With HW-reduced ACPI Linux won't calibrate against the PIT,
 * and without kvmclock it has no other source, so we pass it on the cmdline.
 */
uint32_t x86_tsc_khz(struct vcpu *vcpu);

void x86_dump_regs(struct vcpu *vcpu);
