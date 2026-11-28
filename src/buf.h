#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Growable little-endian write buffer and a bounds-checked reader for snapshot data. */

struct sbuf {
	uint8_t *p;
	size_t len, cap;
};

static inline void sb_put(struct sbuf *b, const void *src, size_t n)
{
	if (b->len + n > b->cap) {
		size_t cap = b->cap ? b->cap : 4096;
		while (cap < b->len + n)
			cap *= 2;
		b->p = realloc(b->p, cap);
		b->cap = cap;
	}
	memcpy(b->p + b->len, src, n);
	b->len += n;
}

static inline void sb_u8(struct sbuf *b, uint8_t v)   { sb_put(b, &v, 1); }
static inline void sb_u16(struct sbuf *b, uint16_t v) { sb_put(b, &v, 2); }
static inline void sb_u32(struct sbuf *b, uint32_t v) { sb_put(b, &v, 4); }
static inline void sb_u64(struct sbuf *b, uint64_t v) { sb_put(b, &v, 8); }

struct rbuf {
	const uint8_t *p;
	size_t len, off;
	bool err;
};

static inline void rb_get(struct rbuf *r, void *dst, size_t n)
{
	if (r->err || r->off + n > r->len) {
		r->err = true;
		memset(dst, 0, n);
		return;
	}
	memcpy(dst, r->p + r->off, n);
	r->off += n;
}

static inline uint8_t  rb_u8(struct rbuf *r)  { uint8_t v;  rb_get(r, &v, 1); return v; }
static inline uint16_t rb_u16(struct rbuf *r) { uint16_t v; rb_get(r, &v, 2); return v; }
static inline uint32_t rb_u32(struct rbuf *r) { uint32_t v; rb_get(r, &v, 4); return v; }
static inline uint64_t rb_u64(struct rbuf *r) { uint64_t v; rb_get(r, &v, 8); return v; }
