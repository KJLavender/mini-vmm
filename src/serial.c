#include "serial.h"

#include <string.h>
#include <time.h>
#include <unistd.h>

/* Register offsets */
#define UART_RX  0 /* DLAB=0 read */
#define UART_TX  0 /* DLAB=0 write */
#define UART_DLL 0 /* DLAB=1 */
#define UART_IER 1 /* DLAB=0 */
#define UART_DLM 1 /* DLAB=1 */
#define UART_IIR 2 /* read */
#define UART_FCR 2 /* write */
#define UART_LCR 3
#define UART_MCR 4
#define UART_LSR 5
#define UART_MSR 6
#define UART_SCR 7

#define UART_IER_RDI  0x01
#define UART_IER_THRI 0x02

#define UART_IIR_NO_INT 0x01
#define UART_IIR_THRI   0x02
#define UART_IIR_RDI    0x04
#define UART_IIR_FIFO   0xc0

#define UART_FCR_ENABLE_FIFO 0x01
#define UART_FCR_CLEAR_RCVR  0x02

#define UART_LCR_DLAB 0x80

#define UART_MCR_DTR  0x01
#define UART_MCR_RTS  0x02
#define UART_MCR_OUT1 0x04
#define UART_MCR_OUT2 0x08
#define UART_MCR_LOOP 0x10

#define UART_LSR_DR   0x01
#define UART_LSR_THRE 0x20
#define UART_LSR_TEMT 0x40

#define UART_MSR_CTS 0x10
#define UART_MSR_DSR 0x20
#define UART_MSR_RI  0x40
#define UART_MSR_DCD 0x80

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

void serial_hold_output(struct serial *s)
{
	pthread_mutex_lock(&s->lock);
	s->hold = true;
	pthread_mutex_unlock(&s->lock);
}

void serial_unhold(struct serial *s)
{
	pthread_mutex_lock(&s->lock);
	if (s->held.len && write(s->out_fd, s->held.p, s->held.len) < 0) {
		/* nothing sensible to do */
	}
	s->held.len = 0;
	s->hold = false;
	pthread_mutex_unlock(&s->lock);
}

double serial_take_held(struct serial *s, struct sbuf *out)
{
	pthread_mutex_lock(&s->lock);
	double since = s->held.len ? s->held_since_ms : 0;
	sb_put(out, s->held.p, s->held.len);
	s->held.len = 0;
	pthread_mutex_unlock(&s->lock);
	return since;
}

void serial_init(struct serial *s, struct vm *vm, int irq, int out_fd)
{
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	s->vm = vm;
	s->irq = irq;
	s->out_fd = out_fd;
	s->mcr = UART_MCR_OUT2;
}

static uint8_t iir(struct serial *s)
{
	uint8_t fifo = (s->fcr & UART_FCR_ENABLE_FIFO) ? UART_IIR_FIFO : 0;
	if ((s->ier & UART_IER_RDI) && s->rx_count)
		return fifo | UART_IIR_RDI;
	if ((s->ier & UART_IER_THRI) && s->thr_empty_pending)
		return fifo | UART_IIR_THRI;
	return fifo | UART_IIR_NO_INT;
}

/* ISA IRQs are edge triggered: pulse the line whenever an interrupt is pending. */
static void update_irq(struct serial *s)
{
	if (!s->vm || (iir(s) & UART_IIR_NO_INT))
		return;
	vm_irq_line(s->vm, s->irq, 1);
	vm_irq_line(s->vm, s->irq, 0);
}

static void rx_put(struct serial *s, uint8_t c)
{
	if (s->rx_count == SERIAL_RX_SIZE)
		return;
	s->rx[(s->rx_head + s->rx_count) % SERIAL_RX_SIZE] = c;
	s->rx_count++;
}

static uint8_t rx_get(struct serial *s)
{
	if (!s->rx_count)
		return 0;
	uint8_t c = s->rx[s->rx_head];
	s->rx_head = (s->rx_head + 1) % SERIAL_RX_SIZE;
	s->rx_count--;
	return c;
}

/* In loopback mode the modem outputs are wired back to the modem inputs. */
static uint8_t msr(struct serial *s)
{
	if (!(s->mcr & UART_MCR_LOOP))
		return UART_MSR_DCD | UART_MSR_DSR | UART_MSR_CTS;
	uint8_t v = 0;
	if (s->mcr & UART_MCR_RTS)  v |= UART_MSR_CTS;
	if (s->mcr & UART_MCR_DTR)  v |= UART_MSR_DSR;
	if (s->mcr & UART_MCR_OUT1) v |= UART_MSR_RI;
	if (s->mcr & UART_MCR_OUT2) v |= UART_MSR_DCD;
	return v;
}

static void serial_write(struct serial *s, uint16_t off, uint8_t v)
{
	bool dlab = s->lcr & UART_LCR_DLAB;

	switch (off) {
	case UART_TX:
		if (dlab) {
			s->dll = v;
			break;
		}
		if (s->mcr & UART_MCR_LOOP) {
			rx_put(s, v);
		} else if (s->hold) {
			if (!s->held.len)
				s->held_since_ms = now_ms();
			sb_u8(&s->held, v);
		} else if (write(s->out_fd, &v, 1) < 0) {
			/* nothing sensible to do: the guest can't see host errors */
		}
		/* Transmission is instant, so THR is empty again right away. */
		s->thr_empty_pending = true;
		update_irq(s);
		break;
	case UART_IER:
		if (dlab) {
			s->dlm = v;
			break;
		}
		if (!(s->ier & UART_IER_THRI) && (v & UART_IER_THRI))
			s->thr_empty_pending = true;
		s->ier = v & 0x0f;
		update_irq(s);
		break;
	case UART_FCR:
		s->fcr = v;
		if (v & UART_FCR_CLEAR_RCVR)
			s->rx_head = s->rx_count = 0;
		break;
	case UART_LCR:
		s->lcr = v;
		break;
	case UART_MCR:
		s->mcr = v & 0x1f;
		break;
	case UART_SCR:
		s->scr = v;
		break;
	default: /* LSR, MSR are read-only */
		break;
	}
}

static uint8_t serial_read(struct serial *s, uint16_t off)
{
	bool dlab = s->lcr & UART_LCR_DLAB;
	uint8_t v;

	switch (off) {
	case UART_RX:
		if (dlab)
			return s->dll;
		v = rx_get(s);
		update_irq(s);
		return v;
	case UART_IER:
		return dlab ? s->dlm : s->ier;
	case UART_IIR:
		v = iir(s);
		/* Reading IIR acknowledges a THRE interrupt. */
		if ((v & 0x0f) == UART_IIR_THRI)
			s->thr_empty_pending = false;
		return v;
	case UART_LCR:
		return s->lcr;
	case UART_MCR:
		return s->mcr;
	case UART_LSR:
		return UART_LSR_THRE | UART_LSR_TEMT | (s->rx_count ? UART_LSR_DR : 0);
	case UART_MSR:
		return msr(s);
	case UART_SCR:
		return s->scr;
	}
	return 0xff;
}

void serial_pio(struct serial *s, uint16_t offset, uint8_t *data, bool is_write)
{
	pthread_mutex_lock(&s->lock);
	if (is_write)
		serial_write(s, offset, *data);
	else
		*data = serial_read(s, offset);
	pthread_mutex_unlock(&s->lock);
}

size_t serial_rx_push(struct serial *s, const uint8_t *buf, size_t len)
{
	pthread_mutex_lock(&s->lock);
	size_t n = 0;
	while (n < len && s->rx_count < SERIAL_RX_SIZE)
		rx_put(s, buf[n++]);
	update_irq(s);
	pthread_mutex_unlock(&s->lock);
	return n;
}
