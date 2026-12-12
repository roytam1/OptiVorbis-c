/* Vorbis I bit packing reader and writer (specification section 2). */
#include "ov.h"

static u32 ones_mask(unsigned width)
{
	if (width >= 32)
		return 0xFFFFFFFFu;
	if (width == 0)
		return 0;
	return (1u << width) - 1u;
}

static u8 ror8(u8 v, unsigned n)
{
	unsigned x = v;
	n &= 7;
	if (n == 0)
		return v;
	return (u8)(((x >> n) | (x << (8 - n))) & 0xFFu);
}

void br_init(BitReader *br, const u8 *data, size_t len, OVErr *err)
{
	br->data = data;
	br->len = len;
	br->pos = 0;
	br->last = 0;
	br->remaining = 0;
	br->err = err;
}

int br_try_read(BitReader *br, unsigned width, u32 *value)
{
	unsigned rem = br->remaining;

	if (rem >= width) {
		*value = (u32)br->last & ones_mask(width);
		br->remaining = (u8)(rem - width);
		br->last = (u8)(br->last >> width);
		return 1;
	} else {
		unsigned bits_to_read = width - rem;
		unsigned bytes_to_read = 1 + (bits_to_read - 1) / 8;
		u32 partial;
		unsigned i;

		if (br->pos + bytes_to_read > br->len)
			return 0;

		partial = (u32)br->last & ones_mask(rem);
		for (i = 0; i < bytes_to_read; i++)
			partial |= ((u32)br->data[br->pos + i]) << (rem + 8 * i);

		*value = partial & ones_mask(width);
		br->remaining = (u8)(bytes_to_read * 8 - bits_to_read);
		br->last = ror8(br->data[br->pos + bytes_to_read - 1],
		                (unsigned)(8 - br->remaining));
		br->pos += bytes_to_read;
		return 1;
	}
}

u32 br_read(BitReader *br, unsigned width)
{
	u32 v;

	if (!br_try_read(br, width, &v))
		ov_throw(br->err, OVE_EOF, "End of packet");
	return v;
}

int br_read_flag(BitReader *br)
{
	return br_read(br, 1) != 0;
}

size_t br_bits_read(const BitReader *br)
{
	return br->pos * 8 - br->remaining;
}

void bw_init(BitWriter *bw, Buf *out)
{
	bw->out = out;
	bw->byte = 0;
	bw->bits = 0;
}

void bw_write(BitWriter *bw, u32 integer, unsigned width)
{
	unsigned remaining = width;
	unsigned free_bits;
	unsigned n;
	unsigned bytes;
	unsigned rem_bits;
	unsigned i;

	free_bits = 8 - (unsigned)bw->bits;
	n = remaining < free_bits ? remaining : free_bits;

	bw->byte = (u8)(bw->byte | (u8)(((u32)integer & ones_mask(n)) << bw->bits));
	remaining -= n;
	bw->bits = (u8)(bw->bits + n);

	if (bw->bits == 8) {
		buf_push(bw->out, bw->byte);
		bw->byte = 0;
		bw->bits = 0;
	}

	if (remaining == 0)
		return;

	bytes = remaining / 8;
	rem_bits = remaining % 8;

	integer >>= n;

	for (i = 0; i < bytes; i++) {
		buf_push(bw->out, (u8)(integer & 0xFFu));
		integer >>= 8;
	}

	bw->byte = (u8)(integer & 0xFFu);
	bw->bits = (u8)rem_bits;
}

void bw_write_flag(BitWriter *bw, int flag)
{
	bw_write(bw, flag ? 1u : 0u, 1);
}

void bw_finalize(BitWriter *bw)
{
	if (bw->bits > 0) {
		bw->bits = 0;
		buf_push(bw->out, bw->byte);
		bw->byte = 0;
	}
}
