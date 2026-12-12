/* Utility functions: 64-bit integers, buffers, errors, logging, Vorbis math. */
#include "ov.h"
#include <stdarg.h>

int ov_verbosity = 2;

/* ------------------------------------------------------------------ */
/* Allocation                                                          */
/* ------------------------------------------------------------------ */

void ov_fatal_alloc(void)
{
	fprintf(stderr, "Out of memory\n");
	exit(1);
}

void *ov_malloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (!p)
		ov_fatal_alloc();
	return p;
}

void *ov_calloc(size_t n, size_t size)
{
	void *p = calloc(n ? n : 1, size ? size : 1);
	if (!p)
		ov_fatal_alloc();
	return p;
}

void *ov_realloc(void *p, size_t n)
{
	void *q = realloc(p, n ? n : 1);
	if (!q)
		ov_fatal_alloc();
	return q;
}

char *ov_strdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = (char *)ov_malloc(n);
	memcpy(p, s, n);
	return p;
}

/* ------------------------------------------------------------------ */
/* 64-bit unsigned arithmetic                                          */
/* ------------------------------------------------------------------ */

U64 u64_from_u32(u32 v)
{
	U64 r;
	r.hi = 0;
	r.lo = v;
	return r;
}

U64 u64_from_size(size_t v)
{
	U64 r;
	r.hi = 0;
	r.lo = (u32)v;
	return r;
}

int u64_is_zero(U64 a)
{
	return a.hi == 0 && a.lo == 0;
}

int u64_cmp(U64 a, U64 b)
{
	if (a.hi != b.hi)
		return a.hi < b.hi ? -1 : 1;
	if (a.lo != b.lo)
		return a.lo < b.lo ? -1 : 1;
	return 0;
}

U64 u64_add(U64 a, U64 b)
{
	U64 r;
	u32 lo = a.lo + b.lo;
	u32 carry = (lo < a.lo) ? 1 : 0;

	r.lo = lo;
	r.hi = a.hi + b.hi + carry;
	return r;
}

U64 u64_add_u32(U64 a, u32 v)
{
	U64 r;
	u32 lo = a.lo + v;
	u32 carry = (lo < a.lo) ? 1 : 0;

	r.lo = lo;
	r.hi = a.hi + carry;
	return r;
}

U64 u64_add_sat(U64 a, U64 b)
{
	U64 r;
	u32 t, h, lo, carry;
	int ov1, ov2;

	lo = a.lo + b.lo;
	carry = (lo < a.lo) ? 1 : 0;
	t = a.hi + b.hi;
	ov1 = (t < a.hi);
	h = t + carry;
	ov2 = (h < t);
	if (ov1 || ov2) {
		r.hi = 0xFFFFFFFFu;
		r.lo = 0xFFFFFFFFu;
		return r;
	}
	r.hi = h;
	r.lo = lo;
	return r;
}

u32 u64_to_u32_sat(U64 a)
{
	if (a.hi != 0)
		return 0xFFFFFFFFu;
	return a.lo;
}

U64 u64_mul_u32(u32 a, u32 b)
{
	u32 a_lo = a & 0xFFFFu;
	u32 a_hi = a >> 16;
	u32 b_lo = b & 0xFFFFu;
	u32 b_hi = b >> 16;
	u32 p0 = a_lo * b_lo;
	u32 p1 = a_lo * b_hi;
	u32 p2 = a_hi * b_lo;
	u32 p3 = a_hi * b_hi;
	u32 mid = (p0 >> 16) + (p1 & 0xFFFFu) + (p2 & 0xFFFFu);
	U64 r;

	r.lo = (p0 & 0xFFFFu) | (mid << 16);
	r.hi = p3 + (p1 >> 16) + (p2 >> 16) + (mid >> 16);
	return r;
}

u32 u64_to_u32(U64 a)
{
	return a.lo;
}

size_t u64_to_size_sat(U64 a)
{
	if (a.hi != 0)
		return (size_t)-1;
	return (size_t)a.lo;
}

static U64 u64_sub(U64 a, U64 b)
{
	U64 r;
	u32 borrow = (a.lo < b.lo) ? 1 : 0;

	r.lo = a.lo - b.lo;
	r.hi = a.hi - b.hi - borrow;
	return r;
}

static U64 u64_mul_sat(U64 a, U64 b)
{
	U64 result;
	U64 addend;
	int i;

	result = u64_from_u32(0);
	addend = a;
	for (i = 0; i < 32; i++) {
		if (b.lo & (1u << i)) {
			U64 old = result;
			result = u64_add(result, addend);
			if (u64_cmp(result, old) < 0) {
				result.hi = 0xFFFFFFFFu;
				result.lo = 0xFFFFFFFFu;
				return result;
			}
		}
		addend = u64_add(addend, addend);
	}
	if (b.hi != 0) {
		result.hi = 0xFFFFFFFFu;
		result.lo = 0xFFFFFFFFu;
	}
	return result;
}

/* ------------------------------------------------------------------ */
/* 64-bit signed arithmetic (two's complement)                         */
/* ------------------------------------------------------------------ */

I64 i64_from_i32(i32 v)
{
	I64 r;
	r.lo = (u32)v;
	r.hi = (v < 0) ? 0xFFFFFFFFu : 0;
	return r;
}

I64 i64_from_u64_bits(U64 v)
{
	I64 r;
	r.hi = v.hi;
	r.lo = v.lo;
	return r;
}

U64 i64_to_u64_bits(I64 v)
{
	U64 r;
	r.hi = v.hi;
	r.lo = v.lo;
	return r;
}

int i64_cmp(I64 a, I64 b)
{
	int a_neg = (a.hi & 0x80000000u) != 0;
	int b_neg = (b.hi & 0x80000000u) != 0;

	if (a.hi == b.hi) {
		if (a.lo == b.lo)
			return 0;
		return a.lo < b.lo ? -1 : 1;
	}
	if (a_neg != b_neg)
		return a_neg ? -1 : 1;
	return a.hi < b.hi ? -1 : 1;
}

I64 i64_add(I64 a, I64 b)
{
	return u64_add(a, b);
}

I64 i64_add_u32(I64 a, u32 v)
{
	return u64_add_u32(a, v);
}

I64 i64_sub(I64 a, I64 b)
{
	return u64_sub(a, b);
}

I64 i64_neg(I64 a)
{
	I64 zero = i64_from_i32(0);
	return u64_sub(zero, a);
}

I64 i64_sat_sub(I64 a, I64 b)
{
	I64 r = i64_sub(a, b);
	u32 a_sign = a.hi & 0x80000000u;
	u32 b_sign = b.hi & 0x80000000u;
	u32 r_sign = r.hi & 0x80000000u;

	if (a_sign != b_sign && r_sign != a_sign) {
		if (a_sign) {
			r.hi = 0x80000000u;
			r.lo = 0;
		} else {
			r.hi = 0x7FFFFFFFu;
			r.lo = 0xFFFFFFFFu;
		}
	}
	return r;
}

int i64_is_zero(I64 a)
{
	return a.hi == 0 && a.lo == 0;
}

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

void buf_init(Buf *b)
{
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

void buf_free(Buf *b)
{
	free(b->data);
	b->data = NULL;
	b->len = 0;
	b->cap = 0;
}

void buf_clear(Buf *b)
{
	b->len = 0;
}

void buf_reserve(Buf *b, size_t extra)
{
	size_t need;
	size_t cap;

	if (extra > (size_t)-1 - b->len)
		ov_fatal_alloc();
	need = b->len + extra;
	if (need <= b->cap)
		return;
	cap = b->cap ? b->cap : 64;
	while (cap < need) {
		if (cap > (size_t)-1 / 2) {
			cap = need;
			break;
		}
		cap *= 2;
	}
	b->data = (u8 *)ov_realloc(b->data, cap);
	b->cap = cap;
}

void buf_push(Buf *b, u8 v)
{
	if (b->len >= b->cap)
		buf_reserve(b, 1);
	b->data[b->len++] = v;
}

void buf_append(Buf *b, const void *data, size_t len)
{
	if (len == 0)
		return;
	buf_reserve(b, len);
	memcpy(b->data + b->len, data, len);
	b->len += len;
}

void buf_append_zeros(Buf *b, size_t len)
{
	if (len == 0)
		return;
	buf_reserve(b, len);
	memset(b->data + b->len, 0, len);
	b->len += len;
}

void buf_append_u32_le(Buf *b, u32 v)
{
	u8 tmp[4];
	tmp[0] = (u8)(v & 0xFF);
	tmp[1] = (u8)((v >> 8) & 0xFF);
	tmp[2] = (u8)((v >> 16) & 0xFF);
	tmp[3] = (u8)((v >> 24) & 0xFF);
	buf_append(b, tmp, 4);
}

void buf_truncate(Buf *b, size_t len)
{
	if (len < b->len)
		b->len = len;
}

/* ------------------------------------------------------------------ */
/* Errors and logging                                                  */
/* ------------------------------------------------------------------ */

void ov_throw(OVErr *err, int code, const char *fmt, ...)
{
	va_list ap;

	if (!err) {
		va_start(ap, fmt);
		vfprintf(stderr, fmt, ap);
		va_end(ap);
		fputc('\n', stderr);
		exit(1);
	}
	va_start(ap, fmt);
	vsprintf(err->msg, fmt, ap);
	va_end(ap);
	err->code = code;
	longjmp(err->jb, 1);
}

void ov_fail_remux(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "Error while optimizing the input file: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

void ov_log_error(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void ov_log_warn(const char *fmt, ...)
{
	va_list ap;

	if (ov_verbosity < 1)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void ov_log_info(const char *fmt, ...)
{
	va_list ap;

	if (ov_verbosity < 2)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void ov_log_debug(const char *fmt, ...)
{
	va_list ap;

	if (ov_verbosity < 3)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ------------------------------------------------------------------ */
/* Vorbis integer helpers                                              */
/* ------------------------------------------------------------------ */

unsigned ov_ilog(i32 n)
{
	unsigned bits = 0;
	u32 v;

	if (n <= 0)
		return 0;
	v = (u32)n;
	while (v) {
		bits++;
		v >>= 1;
	}
	return bits;
}

static int ov_pow_le(u32 base, u32 exp, u32 limit)
{
	U64 result = u64_from_u32(1);
	U64 b = u64_from_u32(base);
	U64 lim = u64_from_u32(limit);

	while (exp) {
		if (exp & 1) {
			result = u64_mul_sat(result, b);
			if (u64_cmp(result, lim) > 0)
				return 0;
		}
		exp >>= 1;
		if (exp)
			b = u64_mul_sat(b, b);
	}
	return 1;
}

u32 ov_lookup1_values(u32 entries, u16 dimensions)
{
	u32 lo, hi, mid;

	if (dimensions == 0)
		return 0xFFFFFFFFu;
	if (entries == 0)
		return 0;
	if (dimensions == 1)
		return entries;

	lo = 0;
	hi = entries;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2 + ((hi - lo) & 1);
		if (ov_pow_le(mid, (u32)dimensions, entries))
			lo = mid;
		else
			hi = mid - 1;
	}
	return lo;
}

u32 ov_saturating_pow(u32 base, u32 exp)
{
	U64 result = u64_from_u32(1);
	U64 b = u64_from_u32(base);
	U64 lim = u64_from_u32(0xFFFFFFFFu);

	while (exp) {
		if (exp & 1) {
			result = u64_mul_sat(result, b);
			if (u64_cmp(result, lim) > 0)
				return 0xFFFFFFFFu;
		}
		exp >>= 1;
		if (exp)
			b = u64_mul_sat(b, b);
	}
	return u64_to_u32(result);
}
