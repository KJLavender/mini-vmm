#pragma once
#include "vm.h"

/*
 * ACPI tables live in the BIOS area 0xe0000-0xfffff, which the e820 map marks reserved,
 * so the guest kernel never reuses it. The kernel finds the RSDP either through
 * boot_params.acpi_rsdp_addr or by scanning that area for "RSD PTR ".
 */
#define ACPI_RSDP_ADDR 0xe0000ULL
#define ACPI_AREA_END  0x100000ULL

#define IOAPIC_ADDR    0xfec00000U
#define LAPIC_ADDR     0xfee00000U

/* A virtio-mmio device announced in the DSDT as LNRO0005 (what Linux's virtio_mmio matches). */
struct acpi_mmio_dev {
	uint64_t base;
	uint32_t size;
	uint32_t irq;
};

/* Writes RSDP, XSDT, FADT (HW-reduced), MADT, DSDT. Returns the RSDP address. */
uint64_t acpi_build(struct vm *vm, int nr_vcpus, const struct acpi_mmio_dev *devs, int ndevs);
