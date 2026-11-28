#include "linux.h"
#include "x86.h"

#include <asm/bootparam.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HDRS_MAGIC     0x53726448 /* "HdrS" */
#define E820_RAM       1
#define E820_RESERVED  2
#define EBDA_START     0x9fc00ULL
#define LOADER_UNKNOWN 0xff

static uint8_t *read_file(const char *path, size_t *size)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		die_errno(path);
	struct stat st;
	if (fstat(fd, &st) < 0)
		die_errno(path);
	uint8_t *buf = malloc(st.st_size);
	size_t done = 0;
	while (done < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + done, st.st_size - done);
		if (n <= 0)
			die_errno(path);
		done += n;
	}
	close(fd);
	*size = done;
	return buf;
}

static void add_e820(struct boot_params *bp, uint64_t addr, uint64_t size, uint32_t type)
{
	struct boot_e820_entry *e = &bp->e820_table[bp->e820_entries++];
	e->addr = addr;
	e->size = size;
	e->type = type;
}

uint64_t linux_load(struct vm *vm, const char *kernel_path, const char *initrd_path,
		    const char *cmdline, uint64_t rsdp)
{
	size_t ksize;
	uint8_t *k = read_file(kernel_path, &ksize);
	if (ksize < 0x1000)
		die("%s: too small to be a bzImage", kernel_path);

	struct setup_header *hdr = (struct setup_header *)(k + 0x1f1);
	if (hdr->header != HDRS_MAGIC)
		die("%s: no HdrS magic, not a bzImage", kernel_path);
	if (hdr->version < 0x020c)
		die("%s: boot protocol %x.%02x too old (need 2.12 for 64-bit entry)",
		    kernel_path, hdr->version >> 8, hdr->version & 0xff);
	if (!(hdr->xloadflags & XLF_KERNEL_64))
		die("%s: kernel has no 64-bit entry point", kernel_path);

	/* Protected-mode kernel starts right after the real-mode setup sectors. */
	unsigned setup_sects = hdr->setup_sects ? hdr->setup_sects : 4;
	size_t setup_size = (setup_sects + 1) * 512;
	uint64_t load_addr = hdr->pref_address;
	if (load_addr + hdr->init_size > vm->mem_size)
		die("guest memory too small: kernel needs up to 0x%llx",
		    (unsigned long long)(load_addr + hdr->init_size));
	memcpy(gpa(vm, load_addr), k + setup_size, ksize - setup_size);

	/* Zero page: start from the image's own setup header, then fill in loader fields. */
	struct boot_params *bp = gpa(vm, BOOT_PARAMS_ADDR);
	memset(bp, 0, sizeof(*bp));
	size_t hdr_len = 0x202 + k[0x201] - 0x1f1;
	memcpy(&bp->hdr, hdr, hdr_len);
	bp->hdr.type_of_loader = LOADER_UNKNOWN;
	bp->hdr.loadflags |= CAN_USE_HEAP;
	bp->hdr.heap_end_ptr = 0xfe00;
	bp->acpi_rsdp_addr = rsdp; /* boot protocol 2.14+; older kernels scan 0xe0000 */

	size_t cmdlen = strlen(cmdline);
	if (cmdlen >= hdr->cmdline_size || cmdlen >= CMDLINE_MAX)
		die("cmdline too long (%zu bytes, max %u)", cmdlen, hdr->cmdline_size);
	memcpy(gpa(vm, CMDLINE_ADDR), cmdline, cmdlen + 1);
	bp->hdr.cmd_line_ptr = CMDLINE_ADDR;

	if (initrd_path) {
		size_t isize;
		uint8_t *initrd = read_file(initrd_path, &isize);
		/* Put it as high as allowed, page aligned. */
		uint64_t top = vm->mem_size;
		if (top > (uint64_t)hdr->initrd_addr_max + 1)
			top = (uint64_t)hdr->initrd_addr_max + 1;
		uint64_t addr = (top - isize) & ~0xfffULL;
		if (addr < load_addr + hdr->init_size)
			die("guest memory too small for initrd");
		memcpy(gpa(vm, addr), initrd, isize);
		bp->hdr.ramdisk_image = addr;
		bp->hdr.ramdisk_size = isize;
		free(initrd);
	}

	add_e820(bp, 0, EBDA_START, E820_RAM);
	add_e820(bp, EBDA_START, HIMEM_START - EBDA_START, E820_RESERVED);
	add_e820(bp, HIMEM_START, vm->mem_size - HIMEM_START, E820_RAM);

	fprintf(stderr, "mini-vmm: bzImage protocol %x.%02x, loaded at 0x%llx, init_size 0x%x\n",
		hdr->version >> 8, hdr->version & 0xff, (unsigned long long)load_addr,
		hdr->init_size);

	free(k);
	/* 64-bit entry point is 0x200 bytes into the protected-mode kernel. */
	return load_addr + 0x200;
}
