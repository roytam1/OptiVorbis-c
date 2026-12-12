/* Ogg container (RFC 3533) reading, writing and CRC handling. */
#include "ov.h"

/* ------------------------------------------------------------------ */
/* CRC-32 with the Ogg/Vorbis parameters                               */
/* ------------------------------------------------------------------ */

static u32 crc_table[256];
static int crc_table_ready = 0;

static void crc_init(void)
{
	u32 i;
	int j;

	if (crc_table_ready)
		return;
	for (i = 0; i < 256; i++) {
		u32 r = i << 24;
		for (j = 0; j < 8; j++) {
			if (r & 0x80000000u)
				r = (r << 1) ^ 0x04C11DB7u;
			else
				r <<= 1;
		}
		crc_table[i] = r;
	}
	crc_table_ready = 1;
}

u32 ogg_crc32_update(u32 cur, const u8 *data, size_t len)
{
	u32 ret = cur;
	size_t i;

	crc_init();
	for (i = 0; i < len; i++)
		ret = (ret << 8) ^
		      crc_table[(u32)data[i] ^ (ret >> 24)];
	return ret;
}

/* ------------------------------------------------------------------ */
/* Reader                                                             */
/* ------------------------------------------------------------------ */

static OggStream *reader_find_stream(OggReader *r, u32 serial)
{
	size_t i;

	for (i = 0; i < r->stream_count; i++) {
		if (r->streams[i].serial == serial)
			return &r->streams[i];
	}
	return NULL;
}

static OggStream *reader_add_stream(OggReader *r, u32 serial)
{
	OggStream *s;

	if (r->stream_count >= r->stream_cap) {
		size_t cap = r->stream_cap ? r->stream_cap * 2 : 4;
		r->streams = (OggStream *)ov_realloc(
		        r->streams, cap * sizeof(OggStream));
		r->stream_cap = cap;
	}
	s = &r->streams[r->stream_count++];
	memset(s, 0, sizeof(*s));
	s->serial = serial;
	buf_init(&s->pending);
	return s;
}

void ogg_reader_init(OggReader *r, const u8 *data, size_t len,
                     int verify_checksum)
{
	memset(r, 0, sizeof(*r));
	r->data = data;
	r->len = len;
	r->verify_checksum = verify_checksum;
	r->batch.count = 0;
	r->batch.next = 0;
}

static void batch_free_packets(PacketBatch *b)
{
	size_t i;

	for (i = b->next; i < b->count; i++) {
		free(b->packets[i].data);
		b->packets[i].data = NULL;
	}
	b->count = 0;
	b->next = 0;
}

void ogg_reader_free(OggReader *r)
{
	size_t i;

	batch_free_packets(&r->batch);
	for (i = 0; i < r->stream_count; i++)
		buf_free(&r->streams[i].pending);
	free(r->streams);
	r->streams = NULL;
	r->stream_count = 0;
	r->stream_cap = 0;
}

static U64 u64_reader_u64(const u8 *p)
{
	U64 v;
	v.lo = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
	v.hi = (u32)p[4] | ((u32)p[5] << 8) | ((u32)p[6] << 16) |
	       ((u32)p[7] << 24);
	return v;
}

/* Fetches the next page and populates the current batch. Returns 0 at EOF. */
static int reader_parse_page(OggReader *r)
{
	size_t pos = r->pos;
	const u8 *p;
	size_t seg_count;
	size_t seg_size;
	const u8 *lacing;
	const u8 *body;
	u8 flags;
	u32 serial;
	u32 checksum;
	U64 absgp;
	OggStream *st;
	int ends_with_continued;
	size_t i;
	size_t body_pos = 0;

	for (;;) {
		size_t q;
		if (pos + 4 > r->len) {
			r->eof = 1;
			return 0;
		}
		if (memcmp(r->data + pos, "OggS", 4) == 0)
			break;
		/* Recapture: search for the next capture pattern. Trailing
		 * non-Ogg data is ignored, as the reference reader does. */
		q = pos + 1;
		while (q + 4 <= r->len) {
			if (memcmp(r->data + q, "OggS", 4) == 0)
				break;
			q++;
		}
		if (q + 4 > r->len) {
			r->eof = 1;
			return 0;
		}
		pos = q;
	}
	if (pos + 27 > r->len)
		ov_fail_remux("Ogg read error: truncated Ogg page");

	p = r->data + pos;
	if (p[4] != 0)
		ov_fail_remux("Ogg read error: Invalid Ogg stream structure version: %u",
		              (unsigned)p[4]);

	flags = p[5];
	absgp = u64_reader_u64(p + 6);
	serial = (u32)p[14] | ((u32)p[15] << 8) | ((u32)p[16] << 16) |
	         ((u32)p[17] << 24);
	checksum = (u32)p[22] | ((u32)p[23] << 8) | ((u32)p[24] << 16) |
	           ((u32)p[25] << 24);
	seg_count = p[26];
	lacing = p + 27;
	if (pos + 27 + seg_count > r->len)
		ov_fail_remux("Ogg read error: truncated Ogg page");
	seg_size = 0;
	for (i = 0; i < seg_count; i++)
		seg_size += lacing[i];
	body = lacing + seg_count;
	if (pos + 27 + seg_count + seg_size > r->len)
		ov_fail_remux("Ogg read error: truncated Ogg page");

	if (r->verify_checksum) {
		u8 hdr[27];
		u32 calc;
		memcpy(hdr, p, 27);
		hdr[22] = hdr[23] = hdr[24] = hdr[25] = 0;
		calc = ogg_crc32_update(0, hdr, 27);
		calc = ogg_crc32_update(calc, lacing, seg_count);
		calc = ogg_crc32_update(calc, body, seg_size);
		if (calc != checksum)
			ov_fail_remux("Ogg read error: Hash mismatch: found 0x%08lx, calculated 0x%08lx",
			              (unsigned long)checksum,
			              (unsigned long)calc);
	}

	st = reader_find_stream(r, serial);
	if (!st) {
		if (!(flags & 0x02) || (flags & 0x01))
			ov_fail_remux("Ogg read error: Invalid data");
		st = reader_add_stream(r, serial);
	} else {
		if (flags & 0x02)
			ov_fail_remux("Ogg read error: Invalid data");
		if (((flags & 0x01) != 0) != st->prev_ended_with_continued)
			ov_fail_remux("Ogg read error: Invalid data");
	}

	batch_free_packets(&r->batch);
	ends_with_continued = (flags & 0x01) != 0;

	for (i = 0; i < seg_count; i++) {
		size_t seg = lacing[i];
		ends_with_continued = (seg == 255);
		buf_append(&st->pending, body + body_pos, seg);
		body_pos += seg;
		if (seg < 255) {
			Packet *pk;
			if (r->batch.count >= OGG_MAX_PAGE_PACKETS)
				ov_fail_remux("Ogg read error: too many packets in page");
			pk = &r->batch.packets[r->batch.count];
			pk->len = st->pending.len;
			pk->data = st->pending.data;
			buf_init(&st->pending);
			pk->serial = serial;
			pk->first_in_stream =
			        ((flags & 0x02) != 0) && (r->batch.count == 0);
			pk->last_in_stream = 0;
			pk->last_in_page = 0;
			pk->absgp_page = absgp;
			pk->checksum_page = checksum;
			r->batch.count++;
		}
	}
	st->prev_ended_with_continued = ends_with_continued;

	if (r->batch.count > 0) {
		r->batch.packets[r->batch.count - 1].last_in_page = 1;
		if (flags & 0x04)
			r->batch.packets[r->batch.count - 1].last_in_stream = 1;
	}
	r->batch.next = 0;
	r->pos = pos + 27 + seg_count + seg_size;
	return 1;
}

int ogg_reader_next(OggReader *r, Packet *out)
{
	for (;;) {
		if (r->batch.next < r->batch.count) {
			Packet *p = &r->batch.packets[r->batch.next++];
			*out = *p;
			p->data = NULL;
			return 1;
		}
		if (r->eof)
			return 0;
		if (!reader_parse_page(r))
			return 0;
	}
}

/* ------------------------------------------------------------------ */
/* Writer                                                             */
/* ------------------------------------------------------------------ */

void page_writer_init(PageWriter *w)
{
	memset(w, 0, sizeof(*w));
	buf_init(&w->data);
	w->first_page = 1;
	w->sequence = 0;
}

void page_writer_free(PageWriter *w)
{
	buf_free(&w->data);
	free(w->packet_offsets);
	free(w->packet_lens);
	free(w->packet_gps);
	memset(w, 0, sizeof(*w));
}

static void writer_add_packet_meta(PageWriter *w, size_t offset, size_t len,
                                   I64 gp)
{
	if (w->packet_count >= w->packet_cap) {
		size_t cap = w->packet_cap ? w->packet_cap * 2 : 8;
		w->packet_offsets = (size_t *)ov_realloc(
		        w->packet_offsets, cap * sizeof(size_t));
		w->packet_lens = (size_t *)ov_realloc(
		        w->packet_lens, cap * sizeof(size_t));
		w->packet_gps = (U64 *)ov_realloc(
		        w->packet_gps, cap * sizeof(U64));
		w->packet_cap = cap;
	}
	w->packet_offsets[w->packet_count] = offset;
	w->packet_lens[w->packet_count] = len;
	w->packet_gps[w->packet_count] = i64_to_u64_bits(gp);
	w->packet_count++;
}

static void writer_flush_page(PageWriter *w, Buf *out, u32 serial,
                              int last_page)
{
	size_t page_start = out->len;
	size_t start;
	size_t end;
	size_t i;
	u8 flags = 0;
	U64 granule;
	int have_granule = 0;
	u8 hdr[27];
	u32 crc;

	if (w->cont_start_valid)
		flags |= 0x01;
	if (w->first_page)
		flags |= 0x02;
	if (last_page)
		flags |= 0x04;

	/* Determine the granule position: that of the last packet that
	 * finishes in this page, or all ones if none does. */
	for (i = 0; i < w->packet_count; i++) {
		if (!(i + 1 == w->packet_count && w->overflow_valid)) {
			granule = w->packet_gps[i];
			have_granule = 1;
		}
	}
	if (!have_granule) {
		granule.hi = 0xFFFFFFFFu;
		granule.lo = 0xFFFFFFFFu;
	}

	memcpy(hdr, "OggS", 4);
	hdr[4] = 0;
	hdr[5] = flags;
	hdr[6] = (u8)(granule.lo & 0xFF);
	hdr[7] = (u8)((granule.lo >> 8) & 0xFF);
	hdr[8] = (u8)((granule.lo >> 16) & 0xFF);
	hdr[9] = (u8)((granule.lo >> 24) & 0xFF);
	hdr[10] = (u8)(granule.hi & 0xFF);
	hdr[11] = (u8)((granule.hi >> 8) & 0xFF);
	hdr[12] = (u8)((granule.hi >> 16) & 0xFF);
	hdr[13] = (u8)((granule.hi >> 24) & 0xFF);
	hdr[14] = (u8)(serial & 0xFF);
	hdr[15] = (u8)((serial >> 8) & 0xFF);
	hdr[16] = (u8)((serial >> 16) & 0xFF);
	hdr[17] = (u8)((serial >> 24) & 0xFF);
	hdr[18] = (u8)(w->sequence & 0xFF);
	hdr[19] = (u8)((w->sequence >> 8) & 0xFF);
	hdr[20] = (u8)((w->sequence >> 16) & 0xFF);
	hdr[21] = (u8)((w->sequence >> 24) & 0xFF);
	hdr[22] = hdr[23] = hdr[24] = hdr[25] = 0;
	hdr[26] = (u8)w->segment_count;

	buf_append(out, hdr, 27);
	buf_append(out, w->lacing, w->segment_count);

	for (i = 0; i < w->packet_count; i++) {
		start = 0;
		if (i == 0 && w->cont_start_valid)
			start = w->cont_start;
		end = w->packet_lens[i];
		if (i + 1 == w->packet_count && w->overflow_valid)
			end = w->overflow_offset;
		if (end > start)
			buf_append(out, w->data.data + w->packet_offsets[i] + start,
			           end - start);
	}

	crc = ogg_crc32_update(0, out->data + page_start, 27);
	crc = ogg_crc32_update(crc, out->data + page_start + 27,
	                       w->segment_count);
	crc = ogg_crc32_update(crc, out->data + page_start + 27 +
	                       w->segment_count,
	                       out->len - page_start - 27 - w->segment_count);
	out->data[page_start + 22] = (u8)(crc & 0xFF);
	out->data[page_start + 23] = (u8)((crc >> 8) & 0xFF);
	out->data[page_start + 24] = (u8)((crc >> 16) & 0xFF);
	out->data[page_start + 25] = (u8)((crc >> 24) & 0xFF);

	w->first_page = 0;
	w->sequence++;
	w->segment_count = 0;

	if (w->overflow_valid) {
		size_t last = w->packet_count - 1;
		size_t last_off = w->packet_offsets[last];
		size_t last_len = w->packet_lens[last];
		size_t cont = w->overflow_offset;

		if (last_len > 0)
			memmove(w->data.data, w->data.data + last_off, last_len);
		w->data.len = last_len;
		w->packet_count = 1;
		w->packet_offsets[0] = 0;
		w->packet_lens[0] = last_len;
		w->packet_gps[0] = w->packet_gps[last];
		w->cont_start_valid = 1;
		w->cont_start = cont;
		w->overflow_valid = 0;
		w->overflow_offset = 0;
	} else {
		w->packet_count = 0;
		w->data.len = 0;
		w->cont_start_valid = 0;
		w->cont_start = 0;
	}
}

void page_writer_write_packet(PageWriter *w, Buf *out, const u8 *data,
                              size_t len, u32 serial, int end_stream,
                              int end_page, I64 granule)
{
	size_t needed_segments = len / 255 + 1;
	size_t last_segment_size = len % 255;
	size_t segment_in_page = w->segment_count;
	size_t segment_i;
	int at_page_end = 0;

	writer_add_packet_meta(w, w->data.len, len, granule);
	buf_append(&w->data, data, len);

	for (segment_i = 0; segment_i < needed_segments; segment_i++) {
		at_page_end = 0;
		if (segment_i + 1 < needed_segments)
			w->lacing[segment_in_page] = 255;
		else
			w->lacing[segment_in_page] = (u8)last_segment_size;
		w->segment_count = (u32)segment_in_page + 1;
		segment_in_page = (segment_in_page + 1) % 255;
		if (segment_in_page == 0) {
			if (segment_i + 1 < needed_segments) {
				w->overflow_valid = 1;
				w->overflow_offset = (segment_i + 1) * 255;
				writer_flush_page(w, out, serial, 0);
			} else {
				writer_flush_page(w, out, serial, end_stream);
				w->overflow_valid = 0;
				w->cont_start_valid = 0;
			}
			at_page_end = 1;
		}
	}

	if ((end_page || end_stream) && !at_page_end) {
		writer_flush_page(w, out, serial, end_stream);
		w->cont_start_valid = 0;
	}

	w->last_page_written = end_stream;
}
