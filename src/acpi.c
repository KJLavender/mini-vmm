#include "acpi.h"
#include "serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OEM_ID       "MINVMM"
#define OEM_TABLE_ID "MINIVMM "
#define CREATOR_ID   "MVMM"

/* FADT flags / IA-PC boot architecture flags */
#define FADT_F_PWR_BUTTON         (1U << 4)
#define FADT_F_HW_REDUCED_ACPI    (1U << 20)
#define IAPC_VGA_NOT_PRESENT      (1U << 2)
#define IAPC_CMOS_RTC_NOT_PRESENT (1U << 5)

#define MADT_PCAT_COMPAT     1U
#define MADT_LAPIC           0
#define MADT_IOAPIC          1
#define MADT_LAPIC_ENABLED   1U

#define ACPI_HDR_LEN  36
#define FADT_LEN      276
#define FADT_REVISION 6

/* ---- little-endian writers ---- */

static void put8(uint8_t *p, uint8_t v) { p[0] = v; }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static uint8_t checksum(const uint8_t *p, size_t len)
{
	uint8_t sum = 0;
	for (size_t i = 0; i < len; i++)
		sum += p[i];
	return (uint8_t)-sum;
}

/* Standard 36-byte SDT header; checksum is filled in by finish_table(). */
static void table_header(uint8_t *t, const char sig[4], uint32_t len, uint8_t rev)
{
	memset(t, 0, ACPI_HDR_LEN);
	memcpy(t, sig, 4);
	put32(t + 4, len);
	put8(t + 8, rev);
	memcpy(t + 10, OEM_ID, 6);
	memcpy(t + 16, OEM_TABLE_ID, 8);
	put32(t + 24, 1);
	memcpy(t + 28, CREATOR_ID, 4);
	put32(t + 32, 1);
}

static void finish_table(uint8_t *t)
{
	uint32_t len;
	memcpy(&len, t + 4, 4);
	t[9] = 0;
	t[9] = checksum(t, len);
}

/* ---- tiny AML builder (just what the DSDT needs) ---- */

struct aml {
	uint8_t *buf;
	size_t len, cap;
};

static void aml_byte(struct aml *a, uint8_t b)
{
	if (a->len >= a->cap)
		die("ACPI: DSDT does not fit");
	a->buf[a->len++] = b;
}

static void aml_bytes(struct aml *a, const void *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		aml_byte(a, ((const uint8_t *)p)[i]);
}

/*
 * PkgLength counts itself, so encode the body length plus the 1..4 bytes of encoding.
 * Body is already in a->buf[start..len); shift it right to make room.
 */
static void aml_pkg_close(struct aml *a, size_t start)
{
	size_t body = a->len - start;
	uint8_t enc[4];
	int n;

	if (body + 1 < 0x40) {
		n = 1;
		enc[0] = body + 1;
	} else {
		size_t total = 0;
		for (n = 2; n <= 4; n++) {
			total = body + n;
			if (total < (1UL << (4 + 8 * (n - 1))))
				break;
		}
		if (n > 4)
			die("ACPI: AML package too large");
		enc[0] = ((n - 1) << 6) | (total & 0x0f);
		for (int i = 1; i < n; i++)
			enc[i] = (total >> (4 + 8 * (i - 1))) & 0xff;
	}
	if (a->len + n > a->cap)
		die("ACPI: DSDT does not fit");
	memmove(a->buf + start + n, a->buf + start, body);
	memcpy(a->buf + start, enc, n);
	a->len += n;
}

static void aml_nameseg(struct aml *a, const char *seg)
{
	if (seg[0] == '\\') {
		aml_byte(a, '\\');
		seg++;
	}
	if (strlen(seg) != 4)
		die("ACPI: name segment '%s' must be 4 chars", seg);
	aml_bytes(a, seg, 4);
}

static void aml_integer(struct aml *a, uint64_t v)
{
	if (v == 0) {
		aml_byte(a, 0x00); /* ZeroOp */
	} else if (v == 1) {
		aml_byte(a, 0x01); /* OneOp */
	} else if (v <= 0xff) {
		aml_byte(a, 0x0a);
		aml_byte(a, v);
	} else if (v <= 0xffff) {
		aml_byte(a, 0x0b);
		aml_bytes(a, &v, 2);
	} else if (v <= 0xffffffff) {
		aml_byte(a, 0x0c);
		aml_bytes(a, &v, 4);
	} else {
		aml_byte(a, 0x0e);
		aml_bytes(a, &v, 8);
	}
}

static void aml_name_string(struct aml *a, const char *name, const char *s)
{
	aml_byte(a, 0x08); /* NameOp */
	aml_nameseg(a, name);
	aml_byte(a, 0x0d); /* StringPrefix */
	aml_bytes(a, s, strlen(s) + 1);
}

static void aml_name_integer(struct aml *a, const char *name, uint64_t v)
{
	aml_byte(a, 0x08);
	aml_nameseg(a, name);
	aml_integer(a, v);
}

/* Name(_CRS, ResourceTemplate() { Memory32Fixed(ReadWrite, base, size) Interrupt(...) {irq} }) */
static void aml_mmio_crs(struct aml *a, uint32_t base, uint32_t size, uint32_t irq)
{
	uint8_t res[12 + 9 + 2];
	uint8_t *p = res;

	/* Memory32Fixed: tag 0x86, length 9, read/write */
	put8(p, 0x86); put16(p + 1, 9); put8(p + 3, 1);
	put32(p + 4, base); put32(p + 8, size);
	p += 12;
	/* Extended Interrupt: tag 0x89, length 6, consumer + edge + active high, 1 irq */
	put8(p, 0x89); put16(p + 1, 6); put8(p + 3, 0x03); put8(p + 4, 1);
	put32(p + 5, irq);
	p += 9;
	/* End tag */
	put8(p, 0x79); put8(p + 1, 0);

	aml_byte(a, 0x08);
	aml_nameseg(a, "_CRS");
	aml_byte(a, 0x11); /* BufferOp */
	size_t start = a->len;
	aml_integer(a, sizeof(res));
	aml_bytes(a, res, sizeof(res));
	aml_pkg_close(a, start);
}

/* EisaId("PNP0501"): three 5-bit letters + 4 hex digits, stored big-endian. */
static uint32_t eisa_id(const char *id)
{
	uint32_t v = ((id[0] - '@') << 26) | ((id[1] - '@') << 21) | ((id[2] - '@') << 16);
	v |= strtoul(id + 3, NULL, 16);
	return __builtin_bswap32(v);
}

/*
 * Name(_CRS, ResourceTemplate() { IO(Decode16, port, port, 0, len) IRQNoFlags() {irq} })
 * With HW-reduced ACPI Linux sets up no legacy ISA IRQs, so the UART's IRQ only works
 * if the DSDT declares it.
 */
static void aml_isa_crs(struct aml *a, uint16_t port, uint8_t len, uint8_t irq)
{
	uint8_t res[8 + 3 + 2];
	put8(res, 0x47); put8(res + 1, 1);            /* IO port descriptor, 16-bit decode */
	put16(res + 2, port); put16(res + 4, port);
	put8(res + 6, 0); put8(res + 7, len);
	put8(res + 8, 0x22); put16(res + 9, 1U << irq); /* IRQNoFlags: edge, active high */
	put8(res + 11, 0x79); put8(res + 12, 0);        /* End tag */

	aml_byte(a, 0x08);
	aml_nameseg(a, "_CRS");
	aml_byte(a, 0x11);
	size_t start = a->len;
	aml_integer(a, sizeof(res));
	aml_bytes(a, res, sizeof(res));
	aml_pkg_close(a, start);
}

static void aml_device_begin(struct aml *a, const char *name, size_t *start)
{
	aml_byte(a, 0x5b); /* ExtOpPrefix */
	aml_byte(a, 0x82); /* DeviceOp */
	*start = a->len;
	aml_nameseg(a, name);
}

static size_t build_dsdt(uint8_t *t, size_t cap, const struct acpi_mmio_dev *devs, int ndevs)
{
	struct aml a = { .buf = t, .len = ACPI_HDR_LEN, .cap = cap };
	size_t dev;

	aml_byte(&a, 0x10); /* ScopeOp */
	size_t scope = a.len;
	aml_nameseg(&a, "\\_SB_");

	aml_device_begin(&a, "COM1", &dev);
	aml_name_integer(&a, "_HID", eisa_id("PNP0501"));
	aml_name_integer(&a, "_UID", 0);
	aml_isa_crs(&a, COM1_BASE, 8, COM1_IRQ);
	aml_pkg_close(&a, dev);

	for (int i = 0; i < ndevs; i++) {
		char name[5];
		snprintf(name, sizeof(name), "V%03X", i & 0xfff);
		aml_device_begin(&a, name, &dev);
		aml_name_string(&a, "_HID", "LNRO0005");
		aml_name_integer(&a, "_UID", i);
		aml_mmio_crs(&a, devs[i].base, devs[i].size, devs[i].irq);
		aml_pkg_close(&a, dev);
	}
	aml_pkg_close(&a, scope);

	table_header(t, "DSDT", a.len, 2);
	finish_table(t);
	return a.len;
}

/* ---- fixed-layout tables ---- */

static size_t build_fadt(uint8_t *t, uint64_t dsdt)
{
	memset(t, 0, FADT_LEN);
	table_header(t, "FACP", FADT_LEN, FADT_REVISION);
	put32(t + 40, (uint32_t)dsdt);                 /* DSDT */
	put16(t + 109, IAPC_VGA_NOT_PRESENT | IAPC_CMOS_RTC_NOT_PRESENT);
	put32(t + 112, FADT_F_HW_REDUCED_ACPI | FADT_F_PWR_BUTTON);
	put8(t + 131, 5);                              /* FADT minor version (ACPI 6.5) */
	put64(t + 140, dsdt);                          /* X_DSDT */
	memcpy(t + 268, "MINIVMM ", 8);                /* hypervisor vendor identity */
	finish_table(t);
	return FADT_LEN;
}

static size_t build_madt(uint8_t *t, int nr_vcpus)
{
	uint8_t *p = t + ACPI_HDR_LEN;
	put32(p, LAPIC_ADDR);
	put32(p + 4, MADT_PCAT_COMPAT);
	p += 8;

	for (int i = 0; i < nr_vcpus; i++) {
		put8(p, MADT_LAPIC);
		put8(p + 1, 8);
		put8(p + 2, i); /* ACPI processor UID */
		put8(p + 3, i); /* APIC ID, matches CPUID set in x86_setup_cpuid() */
		put32(p + 4, MADT_LAPIC_ENABLED);
		p += 8;
	}

	put8(p, MADT_IOAPIC);
	put8(p + 1, 12);
	put8(p + 2, 0);  /* IOAPIC ID */
	put8(p + 3, 0);
	put32(p + 4, IOAPIC_ADDR);
	put32(p + 8, 0); /* GSI base */
	p += 12;

	size_t len = p - t;
	table_header(t, "APIC", len, 6);
	finish_table(t);
	return len;
}

static size_t build_xsdt(uint8_t *t, const uint64_t *entries, int n)
{
	size_t len = ACPI_HDR_LEN + 8 * n;
	table_header(t, "XSDT", len, 1);
	for (int i = 0; i < n; i++)
		put64(t + ACPI_HDR_LEN + 8 * i, entries[i]);
	finish_table(t);
	return len;
}

static void build_rsdp(uint8_t *t, uint64_t xsdt)
{
	memset(t, 0, 36);
	memcpy(t, "RSD PTR ", 8);
	memcpy(t + 9, OEM_ID, 6);
	put8(t + 15, 2);       /* revision 2: has XSDT */
	put32(t + 20, 36);     /* length */
	put64(t + 24, xsdt);
	t[8] = checksum(t, 20);
	t[32] = checksum(t, 36);
}

static uint64_t align16(uint64_t v)
{
	return (v + 15) & ~15ULL;
}

uint64_t acpi_build(struct vm *vm, int nr_vcpus, const struct acpi_mmio_dev *devs, int ndevs)
{
	if (nr_vcpus > 255)
		die("ACPI: at most 255 vCPUs (8-bit APIC IDs)");

	memset(gpa(vm, ACPI_RSDP_ADDR), 0, ACPI_AREA_END - ACPI_RSDP_ADDR);

	uint64_t cur = align16(ACPI_RSDP_ADDR + 36);
	uint64_t dsdt = cur;
	cur = align16(cur + build_dsdt(gpa(vm, dsdt), ACPI_AREA_END - cur, devs, ndevs));
	uint64_t fadt = cur;
	cur = align16(cur + build_fadt(gpa(vm, fadt), dsdt));
	uint64_t madt = cur;
	cur = align16(cur + build_madt(gpa(vm, madt), nr_vcpus));
	uint64_t xsdt = cur;
	uint64_t entries[] = { fadt, madt };
	cur = align16(cur + build_xsdt(gpa(vm, xsdt), entries, 2));
	if (cur > ACPI_AREA_END)
		die("ACPI: tables overflow the BIOS area");

	build_rsdp(gpa(vm, ACPI_RSDP_ADDR), xsdt);
	return ACPI_RSDP_ADDR;
}
