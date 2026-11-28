#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include "buf.h"
#include "vm.h"

#define COM1_BASE 0x3f8
#define COM1_IRQ  4
#define SERIAL_RX_SIZE 1024

/*
 * Minimal 16550A-compatible UART: enough for Linux's 8250 driver.
 * Output goes straight to out_fd; input is queued by serial_rx_push() from another thread.
 */
struct serial {
	pthread_mutex_t lock;
	struct vm *vm; /* NULL: no interrupts (real/long mode blobs) */
	int irq;
	int out_fd;

	uint8_t ier, lcr, mcr, scr, fcr, dll, dlm;
	bool thr_empty_pending; /* THRE interrupt raised and not yet acknowledged */

	uint8_t rx[SERIAL_RX_SIZE];
	unsigned rx_head, rx_count;

	/* Remus output buffering: hold guest output until its checkpoint is committed. */
	bool hold;
	struct sbuf held;
	double held_since_ms; /* when the oldest held byte was produced */
};

void serial_init(struct serial *s, struct vm *vm, int irq, int out_fd);
/* offset is 0..7 relative to the base port; one byte per call. */
void serial_pio(struct serial *s, uint16_t offset, uint8_t *data, bool is_write);
/* Returns how many bytes were queued (may be less than len when the FIFO is full). */
size_t serial_rx_push(struct serial *s, const uint8_t *buf, size_t len);

/* Start holding output instead of writing it to out_fd. */
void serial_hold_output(struct serial *s);
/* Write out whatever is held and stop holding. */
void serial_unhold(struct serial *s);
/* Move everything held so far into out; returns when the oldest byte was produced (0: none). */
double serial_take_held(struct serial *s, struct sbuf *out);
