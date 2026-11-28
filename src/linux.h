#pragma once
#include "vm.h"

/*
 * Load a bzImage (+ optional initrd) following the Linux x86 64-bit boot protocol.
 * Fills boot_params at BOOT_PARAMS_ADDR and returns the 64-bit entry point.
 * rsdp is the ACPI RSDP address (0: none).
 */
uint64_t linux_load(struct vm *vm, const char *kernel_path, const char *initrd_path,
		    const char *cmdline, uint64_t rsdp);
