/* Container-agnostic Vorbis I parsing, optimization and repair. */
#include "ov.h"

/* ------------------------------------------------------------------ */
/* Small byte readers                                                  */
/* ------------------------------------------------------------------ */

static u32 rd_u32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
}

static i32 rd_i32(const u8 *p)
{
	return (i32)rd_u32(p);
}

static void wr_u32_le(Buf *b, u32 v)
{
	buf_append_u32_le(b, v);
}

static void *xrealloc_array(void *p, size_t count, size_t elem)
{
	if (count > (size_t)-1 / (elem ? elem : 1))
		ov_fatal_alloc();
	return ov_realloc(p, count * elem);
}

/* ------------------------------------------------------------------ */
/* Optimizer settings                                                  */
/* ------------------------------------------------------------------ */

void optimizer_settings_default(OptimizerSettings *s)
{
	s->vendor_string_action = OV_VENDOR_APPEND_TAG;
	s->comment_fields_action = OV_COMMENTS_COPY;
}

/* ------------------------------------------------------------------ */
/* Common header validation                                            */
/* ------------------------------------------------------------------ */

static const char *packet_type_name(int type)
{
	switch (type) {
	case OV_PACKET_AUDIO:
		return "audio packet";
	case OV_PACKET_IDENTIFICATION:
		return "identification header packet";
	case OV_PACKET_COMMENT:
		return "comment header packet";
	case OV_PACKET_SETUP:
		return "setup header packet";
	default:
		return "invalid packet";
	}
}

static void common_header_validation(OVErr *err, const u8 *packet, size_t len,
                                     int expected_type, const u8 **body,
                                     size_t *body_len)
{
	int type;

	if (len < 7)
		ov_throw(err, OVE_TOO_SMALL_PACKET,
		         "Too small Vorbis I packet of %lu bytes",
		         (unsigned long)len);

	type = packet[0];
	if (type != OV_PACKET_AUDIO && type != OV_PACKET_IDENTIFICATION &&
	    type != OV_PACKET_COMMENT && type != OV_PACKET_SETUP)
		ov_throw(err, OVE_INVALID_PACKET_TYPE,
		         "Invalid Vorbis I packet type: %d", type);

	if (type != expected_type)
		ov_throw(err, OVE_UNEXPECTED_PACKET_TYPE,
		         "Unexpected Vorbis I packet type: got %s, expected %s",
		         packet_type_name(type), packet_type_name(expected_type));

	if (memcmp(packet + 1, "vorbis", 6) != 0)
		ov_throw(err, OVE_INVALID_PATTERN,
		         "Invalid Vorbis I packet signature, sync or framing pattern");

	*body = packet + 7;
	*body_len = len - 7;
}

/* ------------------------------------------------------------------ */
/* Identification header                                               */
/* ------------------------------------------------------------------ */

int optimizer_init(VorbisOptimizer *opt, const u8 *packet, size_t len,
                   const OptimizerSettings *settings)
{
	const u8 *body;
	size_t body_len;
	u32 version;
	u32 sampling_frequency;
	u16 bs0, bs1;

	memset(opt, 0, sizeof(*opt));
	opt->settings = *settings;
	opt->state = OV_STATE_COMMENT_PARSE;

	if (setjmp(opt->err.jb)) {
		opt->state = OV_STATE_COMMENT_PARSE;
		return opt->err.code;
	}

	common_header_validation(&opt->err, packet, len,
	                         OV_PACKET_IDENTIFICATION, &body, &body_len);

	if (body_len + 7 < 30)
		ov_throw(&opt->err, OVE_GENERIC,
		         "Unexpected Vorbis I identification header packet length: got %lu bytes, expected 30",
		         (unsigned long)(body_len + 7));

	version = rd_u32(body);
	if (version != 0)
		ov_throw(&opt->err, OVE_GENERIC,
		         "Vorbis codec version %lu is not supported",
		         (unsigned long)version);

	if (body[4] == 0)
		ov_throw(&opt->err, OVE_GENERIC,
		         "Invalid number of audio channels: 0");
	opt->id.channels = body[4];

	sampling_frequency = rd_u32(body + 5);
	if (sampling_frequency == 0)
		ov_throw(&opt->err, OVE_GENERIC,
		         "Invalid sampling frequency: 0");
	opt->id.sampling_frequency = sampling_frequency;

	opt->id.maximum_bitrate = rd_i32(body + 9);
	opt->id.nominal_bitrate = rd_i32(body + 13);
	opt->id.minimum_bitrate = rd_i32(body + 17);

	bs0 = (u16)(1u << (body[21] & 0x0F));
	bs1 = (u16)(1u << (body[21] >> 4));
	if (bs0 < 64 || bs0 > 8192 || bs1 < 64 || bs1 > 8192 || bs0 > bs1)
		ov_throw(&opt->err, OVE_GENERIC,
		         "Invalid Vorbis I block sizes: %u, %u",
		         (unsigned)bs0, (unsigned)bs1);
	opt->id.small_blocksize = bs0;
	opt->id.big_blocksize = bs1;

	ov_log_info("Vorbis identification header: %u channel(s), %lu Hz sampling frequency, "
	            "minimum, nominal and maximum bitrates: %ld, %ld and %ld, blocksizes %u and %u",
	            (unsigned)opt->id.channels,
	            (unsigned long)opt->id.sampling_frequency,
	            (long)opt->id.minimum_bitrate,
	            (long)opt->id.nominal_bitrate,
	            (long)opt->id.maximum_bitrate,
	            (unsigned)bs0, (unsigned)bs1);

	return 0;
}

/* ------------------------------------------------------------------ */
/* Comment header parsing                                              */
/* ------------------------------------------------------------------ */

static int ends_with_tag_and_separator(const u8 *s, size_t len)
{
	size_t n;

	n = strlen(OV_SHORT_VERSION_TAG);
	if (len >= n && memcmp(s + len - n, OV_SHORT_VERSION_TAG, n) == 0) {
		size_t p = len - n;
		if (p >= 2 && memcmp(s + p - 2, "; ", 2) == 0)
			return 1;
	}
	n = strlen(OV_VERSION_TAG);
	if (len >= n && memcmp(s + len - n, OV_VERSION_TAG, n) == 0) {
		size_t p = len - n;
		if (p >= 2 && memcmp(s + p - 2, "; ", 2) == 0)
			return 1;
	}
	return 0;
}

static void set_vendor(CommentData *c, int action, const u8 *raw, size_t raw_len)
{
	const char *tag = OV_VERSION_TAG;
	Buf b;

	buf_init(&b);
	switch (action) {
	case OV_VENDOR_COPY:
		buf_append(&b, raw, raw_len);
		break;
	case OV_VENDOR_REPLACE:
		buf_append(&b, tag, strlen(tag));
		break;
	case OV_VENDOR_APPEND_TAG:
		buf_append(&b, raw, raw_len);
		if (!ends_with_tag_and_separator(raw, raw_len)) {
			buf_append(&b, "; ", 2);
			buf_append(&b, tag, strlen(tag));
		}
		break;
	case OV_VENDOR_APPEND_SHORT_TAG:
		tag = OV_SHORT_VERSION_TAG;
		buf_append(&b, raw, raw_len);
		if (!ends_with_tag_and_separator(raw, raw_len)) {
			buf_append(&b, "; ", 2);
			buf_append(&b, tag, strlen(tag));
		}
		break;
	case OV_VENDOR_EMPTY:
	default:
		break;
	}
	c->vendor = b.data;
	c->vendor_len = b.len;
	c->vendor_present = 1;
}

static void setup_comment_empty(CommentData *c)
{
	if (!c->vendor_present) {
		c->vendor = NULL;
		c->vendor_len = 0;
		c->vendor_present = 1;
	}
}

static void analyze_comment(VorbisOptimizer *opt, const u8 *packet, size_t len)
{
	const u8 *body;
	size_t body_len;
	u32 vendor_len;
	u32 comment_count;
	size_t pos;
	int truncated = 0;

	/* End-of-packet while decoding the comment header is non-fatal. */
	if (len < 7) {
		body = NULL;
		body_len = 0;
	} else {
		common_header_validation(&opt->err, packet, len,
		                         OV_PACKET_COMMENT, &body, &body_len);
	}

	/* The body starts with a 32-bit vendor string length. */
	if (body_len < 4) {
		truncated = 1;
	} else {
		vendor_len = rd_u32(body);
		if ((size_t)vendor_len + 4 > body_len) {
			truncated = 1;
		} else {
			const u8 *raw = body + 4;
			ov_log_info("Encoder vendor string: %.*s",
			            (int)vendor_len, (const char *)raw);
			set_vendor(&opt->comment, opt->settings.vendor_string_action,
			           raw, vendor_len);

			pos = 4 + (size_t)vendor_len;
			if (pos + 4 > body_len) {
				truncated = 1;
			} else {
				comment_count = rd_u32(body + pos);
				pos += 4;
				ov_log_info("User comment count: %lu",
				            (unsigned long)comment_count);
				if (opt->settings.comment_fields_action ==
				    OV_COMMENTS_COPY) {
					while (comment_count > 0) {
						u32 clen;
						if (pos + 4 > body_len) {
							truncated = 1;
							break;
						}
						clen = rd_u32(body + pos);
						pos += 4;
						if (pos + (size_t)clen > body_len) {
							truncated = 1;
							break;
						}
						opt->comment.comments = (u8 **)xrealloc_array(
						        opt->comment.comments,
						        opt->comment.comment_count + 1,
						        sizeof(u8 *));
						opt->comment.comment_lens =
						        (size_t *)xrealloc_array(
						                opt->comment.comment_lens,
						                opt->comment.comment_count + 1,
						                sizeof(size_t));
						opt->comment.comments[opt->comment.comment_count] =
						        (u8 *)ov_malloc((size_t)clen + 1);
						memcpy(opt->comment.comments[opt->comment.comment_count],
						       body + pos, clen);
						opt->comment.comment_lens[opt->comment.comment_count] =
						        (size_t)clen;
						opt->comment.comment_count++;
						ov_log_info("User comment: %.*s",
						            (int)clen, (const char *)(body + pos));
						pos += clen;
						comment_count--;
					}
				}
			}
		}
	}
	setup_comment_empty(&opt->comment);
	if (truncated)
		ov_log_warn("End of Vorbis packet while decoding the comment header. "
		            "The comment header is likely corrupt, but optimization can continue");

	opt->state = OV_STATE_SETUP_PARSE;
}

/* ------------------------------------------------------------------ */
/* Setup header parsing                                                */
/* ------------------------------------------------------------------ */

static CodebookConfig *add_codebook(SetupData *s)
{
	s->codebooks = (CodebookConfig *)xrealloc_array(
	        s->codebooks, s->codebook_count + 1, sizeof(CodebookConfig));
	memset(&s->codebooks[s->codebook_count], 0,
	       sizeof(CodebookConfig));
	return &s->codebooks[s->codebook_count++];
}

static FloorConfig *add_floor(SetupData *s)
{
	s->floors = (FloorConfig *)xrealloc_array(
	        s->floors, s->floor_count + 1, sizeof(FloorConfig));
	memset(&s->floors[s->floor_count], 0, sizeof(FloorConfig));
	return &s->floors[s->floor_count++];
}

static ResidueConfig *add_residue(SetupData *s)
{
	s->residues = (ResidueConfig *)xrealloc_array(
	        s->residues, s->residue_count + 1, sizeof(ResidueConfig));
	memset(&s->residues[s->residue_count], 0, sizeof(ResidueConfig));
	return &s->residues[s->residue_count++];
}

static MappingConfig *add_mapping(SetupData *s)
{
	s->mappings = (MappingConfig *)xrealloc_array(
	        s->mappings, s->mapping_count + 1, sizeof(MappingConfig));
	memset(&s->mappings[s->mapping_count], 0, sizeof(MappingConfig));
	return &s->mappings[s->mapping_count++];
}

static Mode *add_mode(SetupData *s)
{
	s->modes = (Mode *)xrealloc_array(s->modes, s->mode_count + 1,
	                                  sizeof(Mode));
	memset(&s->modes[s->mode_count], 0, sizeof(Mode));
	return &s->modes[s->mode_count++];
}

static void parse_setup(VorbisOptimizer *opt, const u8 *packet, size_t len)
{
	const u8 *body;
	size_t body_len;
	BitReader br;
	SetupData *s = &opt->setup;
	u32 codebook_count;
	u32 i, j, k;

	common_header_validation(&opt->err, packet, len, OV_PACKET_SETUP,
	                         &body, &body_len);
	if (body_len == 0)
		ov_throw(&opt->err, OVE_TOO_SMALL_PACKET,
		         "Too small Vorbis I packet of %lu bytes",
		         (unsigned long)len);

	br_init(&br, body, body_len, &opt->err);

	codebook_count = br_read(&br, 8) + 1;
	ov_log_info("Codebook count: %lu", (unsigned long)codebook_count);
	for (i = 0; i < codebook_count; i++) {
		u32 sync_pattern;
		u32 dimensions;
		u32 entries;
		u8 *lengths;
		int ordered;
		int sparse;
		u8 lookup_type;
		CodebookConfig *cc;
		size_t e;

		sync_pattern = br_read(&br, 24);
		(void)sync_pattern;
		dimensions = br_read(&br, 16);
		entries = br_read(&br, 24);
		ordered = br_read_flag(&br);
		ov_log_debug("Codebook %lu: %lu dimensions, %lu entries, ordered: %d",
		             (unsigned long)i, (unsigned long)dimensions,
		             (unsigned long)entries, ordered);

		lengths = (u8 *)ov_calloc((size_t)entries + 1, sizeof(u8));
		if (ordered) {
			u32 start_entry = 0;
			u32 codeword_length = br_read(&br, 5) + 1;
			while (start_entry < entries) {
				u32 entries_this_length;
				u32 width;
				if (codeword_length > 32)
					ov_throw(&opt->err, OVE_GENERIC,
					         "A codeword length exceeded the 32 bits limit");
				width = ov_ilog((i32)(entries - start_entry));
				entries_this_length = br_read(&br, width);
				if (entries_this_length > entries - start_entry)
					ov_throw(&opt->err, OVE_GENERIC,
					         "Invalid value in setup header");
				for (e = start_entry;
				     e < start_entry + entries_this_length; e++)
					lengths[e] = (u8)codeword_length;
				start_entry += entries_this_length;
				codeword_length++;
			}
		} else {
			sparse = br_read_flag(&br);
			for (e = 0; e < entries; e++) {
				if (!sparse || br_read_flag(&br))
					lengths[e] = (u8)(br_read(&br, 5) + 1);
				else
					lengths[e] = 0;
			}
		}

		lookup_type = (u8)br_read(&br, 4);
		if (lookup_type != 0 && lookup_type != 1 && lookup_type != 2) {
			free(lengths);
			ov_throw(&opt->err, OVE_GENERIC,
			         "Reserved codebook lookup type: %u",
			         (unsigned)lookup_type);
		}

		cc = add_codebook(s);
		cc->entry_count = entries;
		cc->dimensions = (u16)dimensions;
		cc->vector_lookup_type = lookup_type;
		cc->minimum_value_word = 0;
		cc->delta_value_word = 0;
		cc->value_bits = 0;
		cc->sequence_flag = 0;
		cc->multiplicands = NULL;
		cc->multiplicand_count = 0;

		if (lookup_type != 0) {
			U64 lookup_count;
			size_t count;

			cc->minimum_value_word = br_read(&br, 32);
			cc->delta_value_word = br_read(&br, 32);
			cc->value_bits = (u8)(br_read(&br, 4) + 1);
			cc->sequence_flag = br_read_flag(&br);

			if (lookup_type == 1)
				lookup_count = u64_from_u32(
				        ov_lookup1_values(entries, (u16)dimensions));
			else
				lookup_count = u64_mul_u32(entries, dimensions);
			if (lookup_count.hi != 0)
				ov_throw(&opt->err, OVE_GENERIC,
				         "Too big value for this platform");
			count = (size_t)lookup_count.lo;
			{
				size_t cap = count < 65535 ? count : 65535;
				cc->multiplicands = (u16 *)ov_malloc(
				        (cap ? cap : 1) * sizeof(u16));
				for (j = 0; j < count; j++) {
					if (j >= cap) {
						size_t ncap = cap ? cap * 2 : 1;
						if (ncap > count)
							ncap = count;
						cc->multiplicands = (u16 *)ov_realloc(
						        cc->multiplicands,
						        ncap * sizeof(u16));
						cap = ncap;
					}
					cc->multiplicands[j] =
					        (u16)br_read(&br, cc->value_bits);
				}
			}
			cc->multiplicand_count = count;
		}

		cc->codebook.number = (u16)i;
		cc->codebook.n = entries;
		cc->codebook.recording = 1;
		cc->codebook.freq_len = (U64 *)ov_calloc(
		        (size_t)entries + 1, sizeof(U64));
		cc->codebook.codewords = NULL;
		ht_build(&cc->codebook.tree, lengths, entries, &opt->err);
		free(lengths);
	}

	/* Time domain transforms (unused placeholders) */
	{
		u32 tdt_count = br_read(&br, 6) + 1;
		ov_log_info("Time domain transforms (unused): %lu",
		            (unsigned long)tdt_count);
		for (i = 0; i < tdt_count; i++)
			(void)br_read(&br, 16);
	}

	/* Floor configurations */
	{
		u32 floor_count = br_read(&br, 6) + 1;
		ov_log_info("Floor configurations count: %lu",
		            (unsigned long)floor_count);
		for (i = 0; i < floor_count; i++) {
			u32 floor_type = br_read(&br, 16);
			u32 partitions;
			int maximum_class = -1;
			FloorConfig *fc;
			size_t class_count;
			size_t c;

			if (floor_type != 1) {
				ov_throw(&opt->err, OVE_GENERIC,
				         "Unsupported floor type: %lu",
				         (unsigned long)floor_type);
			}

			fc = add_floor(s);
			partitions = br_read(&br, 5);
			fc->partition_count = partitions;
			fc->partition_class_list = (u8 *)ov_malloc(
			        (partitions ? partitions : 1) * sizeof(u8));
			for (j = 0; j < partitions; j++) {
				u8 cls = (u8)br_read(&br, 4);
				fc->partition_class_list[j] = cls;
				if ((int)cls > maximum_class)
					maximum_class = (int)cls;
			}
			class_count = maximum_class >= 0
			              ? (size_t)maximum_class + 1 : 0;
			fc->class_count = class_count;
			fc->class_dimensions = (u8 *)ov_malloc(
			        (class_count ? class_count : 1) * sizeof(u8));
			fc->class_subclasses = (u8 *)ov_malloc(
			        (class_count ? class_count : 1) * sizeof(u8));
			fc->class_masterbooks = (int *)ov_malloc(
			        (class_count ? class_count : 1) * sizeof(int));
			fc->subclass_books = (int **)ov_malloc(
			        (class_count ? class_count : 1) * sizeof(int *));
			for (c = 0; c < class_count; c++) {
				u32 dim = br_read(&br, 3) + 1;
				u32 subclass = br_read(&br, 2);
				int masterbook = -1;
				int *books;
				u32 book_count;

				fc->class_dimensions[c] = (u8)dim;
				fc->class_subclasses[c] = (u8)subclass;
				if (subclass != 0) {
					u32 mb = br_read(&br, 8);
					if (mb >= s->codebook_count) {
						ov_throw(&opt->err, OVE_GENERIC,
						         "Invalid codebook number referenced: %lu",
						         (unsigned long)mb);
					}
					masterbook = (int)mb;
				}
				fc->class_masterbooks[c] = masterbook;

				book_count = 1u << subclass;
				books = (int *)ov_malloc(
				        (book_count ? book_count : 1) * sizeof(int));
				for (k = 0; k < book_count; k++) {
					u32 raw = br_read(&br, 8);
					if (raw == 0) {
						books[k] = -1;
					} else {
						u32 book = raw - 1;
						if (book >= s->codebook_count) {
							ov_throw(&opt->err, OVE_GENERIC,
							         "Invalid codebook number referenced: %lu",
							         (unsigned long)book);
						}
						books[k] = (int)book;
					}
				}
				fc->subclass_books[c] = books;
			}

			fc->multiplier = (u8)(br_read(&br, 2) + 1);
			fc->range_bits = (u8)br_read(&br, 4);
			{
				size_t max_points =
				        (size_t)fc->partition_count * 8 + 1;
				u16 *x = (u16 *)ov_malloc(max_points * sizeof(u16));
				size_t xcount = 0;
				for (j = 0; j < fc->partition_count; j++) {
					u32 cls = fc->partition_class_list[j];
					u32 d;
					for (d = 0;
					     d < fc->class_dimensions[cls]; d++) {
						u16 v = (u16)br_read(&br, fc->range_bits);
						size_t q;
						int dup = 0;
						for (q = 0; q < xcount; q++) {
							if (x[q] == v) {
								dup = 1;
								break;
							}
						}
						if (dup)
							ov_throw(&opt->err, OVE_GENERIC,
							         "The floor %lu setup data has repeated X points",
							         (unsigned long)i);
						x[xcount++] = v;
					}
				}
				if (xcount > 65)
					ov_throw(&opt->err, OVE_GENERIC,
					         "The floor %lu setup data has more than 65 X points",
					         (unsigned long)i);
				fc->x_list = x;
				fc->x_count = xcount;
			}
		}
	}

	/* Residue configurations */
	{
		u32 residue_count = br_read(&br, 6) + 1;
		ov_log_info("Residue count: %lu", (unsigned long)residue_count);
		for (i = 0; i < residue_count; i++) {
			ResidueConfig *rc;
			u32 residue_type = br_read(&br, 16);
			u32 begin, end, partition_size, classifications, classbook;
			u8 *cascade;
			u32 c;

			if (residue_type > 2)
				ov_throw(&opt->err, OVE_GENERIC,
				         "Reserved residue type: %lu",
				         (unsigned long)residue_type);
			begin = br_read(&br, 24);
			end = br_read(&br, 24);
			if (end < begin)
				end = begin;
			partition_size = br_read(&br, 24) + 1;
			classifications = br_read(&br, 6) + 1;
			classbook = br_read(&br, 8);

			if (classbook >= s->codebook_count ||
			    ov_saturating_pow(classifications,
			                      s->codebooks[classbook].dimensions) >
			            s->codebooks[classbook].entry_count)
				ov_throw(&opt->err, OVE_GENERIC,
				         "Invalid codebook number referenced: %lu",
				         (unsigned long)classbook);

			rc = add_residue(s);
			rc->type = (u16)residue_type;
			rc->begin = begin;
			rc->end = end;
			rc->partition_size = partition_size;
			rc->classifications = (u8)classifications;
			rc->classbook = (u8)classbook;

			cascade = (u8 *)ov_malloc(
			        (size_t)classifications * sizeof(u8));
			for (c = 0; c < classifications; c++) {
				u32 low = br_read(&br, 3);
				u32 high = 0;
				if (br_read_flag(&br))
					high = br_read(&br, 5);
				cascade[c] = (u8)((high << 3) | low);
			}
			rc->books = (int *)ov_malloc(
			        (size_t)classifications * 8 * sizeof(int));
			for (c = 0; c < classifications; c++) {
				for (j = 0; j < 8; j++) {
					if (cascade[c] & (1u << j)) {
						u32 book = br_read(&br, 8);
						if (book >= s->codebook_count)
							ov_throw(&opt->err, OVE_GENERIC,
							         "Invalid codebook number referenced: %lu",
							         (unsigned long)book);
						rc->books[c * 8 + j] = (int)book;
					} else {
						rc->books[c * 8 + j] = -1;
					}
				}
			}
			free(cascade);
		}
	}

	/* Mapping configurations */
	{
		u32 mapping_count = br_read(&br, 6) + 1;
		ov_log_info("Mapping count: %lu",
		            (unsigned long)mapping_count);
		for (i = 0; i < mapping_count; i++) {
			MappingConfig *mc;
			u32 mapping_type = br_read(&br, 16);
			u32 submap_count;
			u32 coupling_steps = 0;
			u32 comp_bits;
			size_t c;

			if (mapping_type != 0)
				ov_throw(&opt->err, OVE_GENERIC,
				         "Reserved mapping type: %lu",
				         (unsigned long)mapping_type);

			mc = add_mapping(s);
			if (br_read_flag(&br))
				submap_count = br_read(&br, 4) + 1;
			else
				submap_count = 1;
			ov_log_debug("Mapping %lu floor and residue submap count: %lu",
			             (unsigned long)i,
			             (unsigned long)submap_count);

			if (br_read_flag(&br)) {
				coupling_steps = br_read(&br, 8) + 1;
				comp_bits = ov_ilog((i32)opt->id.channels - 1);
				mc->channel_mapping_count = coupling_steps;
				mc->channel_mappings = (ChannelMapping *)ov_malloc(
				        coupling_steps * sizeof(ChannelMapping));
				for (c = 0; c < coupling_steps; c++) {
					u32 mag = br_read(&br, comp_bits);
					u32 ang = br_read(&br, comp_bits);
					if (mag == ang ||
					    mag >= opt->id.channels ||
					    ang >= opt->id.channels)
						ov_throw(&opt->err, OVE_GENERIC,
						         "The channel mapping with magnitude channel %lu and angle channel %lu is invalid for %u audio channel(s)",
						         (unsigned long)mag,
						         (unsigned long)ang,
						         (unsigned)opt->id.channels);
					mc->channel_mappings[c].magnitude_channel = (u8)mag;
					mc->channel_mappings[c].angle_channel = (u8)ang;
				}
			}

			(void)br_read(&br, 2);

			mc->mapping_mux_count = opt->id.channels;
			mc->mapping_mux = (u8 *)ov_malloc(
			        (opt->id.channels ? opt->id.channels : 1) * sizeof(u8));
			if (submap_count > 1) {
				for (c = 0; c < opt->id.channels; c++) {
					u32 mux = br_read(&br, 4);
					if (mux >= submap_count)
						ov_throw(&opt->err, OVE_GENERIC,
						         "Invalid channel multiplexing submap: %lu (must be equal or less than %lu)",
						         (unsigned long)mux,
						         (unsigned long)submap_count);
					mc->mapping_mux[c] = (u8)mux;
				}
			} else {
				memset(mc->mapping_mux, 0, opt->id.channels);
			}

			mc->floor_and_residue_mapping_count = submap_count;
			mc->floor_and_residue_mappings =
			        (FloorResidueMapping *)ov_malloc(
			                submap_count * sizeof(FloorResidueMapping));
			for (c = 0; c < submap_count; c++) {
				u32 floor_number;
				u32 residue_number;
				(void)br_read(&br, 8);
				floor_number = br_read(&br, 8);
				if (floor_number >= s->floor_count)
					ov_throw(&opt->err, OVE_GENERIC,
					         "Referenced invalid floor number: %lu",
					         (unsigned long)floor_number);
				residue_number = br_read(&br, 8);
				if (residue_number >= s->residue_count)
					ov_throw(&opt->err, OVE_GENERIC,
					         "Referenced invalid residue number: %lu",
					         (unsigned long)residue_number);
				mc->floor_and_residue_mappings[c].floor_number =
				        (u8)floor_number;
				mc->floor_and_residue_mappings[c].residue_number =
				        (u8)residue_number;
				ov_log_info("Mapping %lu, submap %lu: floor %lu, residue %lu",
				            (unsigned long)i, (unsigned long)c,
				            (unsigned long)floor_number,
				            (unsigned long)residue_number);
			}
		}
	}

	/* Modes */
	{
		u32 mode_count = br_read(&br, 6) + 1;
		ov_log_info("Mode count: %lu", (unsigned long)mode_count);
		for (i = 0; i < mode_count; i++) {
			Mode *m = add_mode(s);
			m->big_block = br_read_flag(&br);
			(void)br_read(&br, 16);
			(void)br_read(&br, 16);
			m->mapping_number = (u8)br_read(&br, 8);
			if (m->mapping_number >= s->mapping_count)
				ov_throw(&opt->err, OVE_GENERIC,
				         "Referenced invalid mapping number: %u",
				         (unsigned)m->mapping_number);
		}
	}

	opt->state = OV_STATE_AUDIO_ANALYZE;
}

/* ------------------------------------------------------------------ */
/* Audio packet analysis / rewriting helpers                           */
/* ------------------------------------------------------------------ */

typedef struct {
	VorbisOptimizer *opt;
	int rewrite;
} AudioCtx;

static void audio_on_bits(AudioCtx *ctx, u32 value, unsigned width)
{
	if (ctx->rewrite)
		bw_write(&ctx->opt->rewrite_bw, value, width);
}

static void audio_on_entry(AudioCtx *ctx, unsigned codebook, u32 entry)
{
	VorbisOptimizer *opt = ctx->opt;

	if (codebook >= opt->setup.codebook_count)
		ov_throw(&opt->err, OVE_GENERIC,
		         "An audio packet referred to an undefined codebook");

	if (!ctx->rewrite) {
		VorbisCodebook *c = &opt->setup.codebooks[codebook].codebook;
		if (entry >= c->n)
			ov_throw(&opt->err, OVE_GENERIC,
			         "Invalid codebook entry decoded");
		c->freq_len[entry] =
		        u64_add_sat(c->freq_len[entry], u64_from_u32(1));
	} else {
		CodebookConfig *cc = &opt->setup.codebooks[codebook];
		HCodeword *cw;
		if (entry >= cc->codebook.n || !cc->codebook.codewords ||
		    cc->codebook.codewords[entry].len == 0)
			ov_throw(&opt->err, OVE_GENERIC,
			         "An audio packet used a codebook entry that was not used during analysis");
		cw = &cc->codebook.codewords[entry];
		bw_write(&opt->rewrite_bw, cw->code, cw->len);
	}
}

static u32 decode_codebook_entry(VorbisOptimizer *opt, BitReader *br,
                                 unsigned codebook_number, AudioCtx *ctx)
{
	VorbisCodebook *c;

	if (codebook_number >= opt->setup.codebook_count)
		ov_throw(&opt->err, OVE_GENERIC,
		         "An audio packet referred to an undefined codebook");
	c = &opt->setup.codebooks[codebook_number].codebook;
	{
		int entry = ht_decode_entry(&c->tree, br);
		audio_on_entry(ctx, codebook_number, (u32)entry);
		return (u32)entry;
	}
}

static int process_floor1(VorbisOptimizer *opt, BitReader *br,
                          FloorConfig *fc, AudioCtx *ctx)
{
	static const u8 range_bits_array[4] = {8, 7, 7, 6};
	int has_energy;
	unsigned range_bits;
	size_t p, k;

	has_energy = br_read_flag(br);
	audio_on_bits(ctx, has_energy ? 1u : 0u, 1);

	if (!has_energy)
		return 0;

	range_bits = range_bits_array[(fc->multiplier - 1) & 3];
	for (k = 0; k < 2; k++) {
		u32 v = br_read(br, range_bits);
		audio_on_bits(ctx, v, range_bits);
	}

	for (p = 0; p < fc->partition_count; p++) {
		unsigned cls = fc->partition_class_list[p];
		unsigned dim = fc->class_dimensions[cls];
		unsigned bits = fc->class_subclasses[cls];
		unsigned csub = (1u << bits) - 1u;
		u32 cval = 0;
		unsigned q;

		if (bits > 0) {
			int masterbook = fc->class_masterbooks[cls];
			cval = decode_codebook_entry(opt, br,
			                             (unsigned)masterbook, ctx);
		}
		for (q = 0; q < dim; q++) {
			int book = fc->subclass_books[cls][cval & csub];
			cval >>= bits;
			if (book >= 0)
				(void)decode_codebook_entry(opt, br,
				                            (unsigned)book, ctx);
		}
	}
	return 1;
}

static void process_residue(VorbisOptimizer *opt, BitReader *br,
                            ResidueConfig *rc, const int *original_masks,
                            size_t original_mask_count, u16 blocksize,
                            AudioCtx *ctx)
{
	const int *masks;
	size_t mask_count;
	u32 vector_size;
	u32 begin, end, n_to_read;
	CodebookConfig *classbook;
	u32 classwords;
	u32 partitions_to_read;
	u32 stride;
	size_t classification_count;
	u32 *classifications;
	u32 pass;
	size_t j;
	u32 i;

	if (rc->type == 2) {
		static const int single[1] = {0};
		masks = single;
		mask_count = 1;
		vector_size = ((u32)blocksize / 2) * (u32)original_mask_count;
	} else {
		masks = original_masks;
		mask_count = original_mask_count;
		vector_size = (u32)blocksize / 2;
	}

	begin = rc->begin < vector_size ? rc->begin : vector_size;
	end = rc->end < vector_size ? rc->end : vector_size;
	n_to_read = end - begin;
	if (n_to_read == 0)
		return;

	classbook = &opt->setup.codebooks[rc->classbook];
	classwords = classbook->dimensions;
	partitions_to_read = n_to_read / rc->partition_size;
	stride = classwords + partitions_to_read;
	classification_count = mask_count * (size_t)stride;
	classifications = (u32 *)ov_calloc(classification_count + 1,
	                                  sizeof(u32));

	for (pass = 0; pass < 8; pass++) {
		u32 partition_count = 0;

		while (partition_count < partitions_to_read) {
			if (pass == 0) {
				for (j = 0; j < mask_count; j++) {
					u32 temp;
					u32 q;
					if (masks[j])
						continue;
					temp = decode_codebook_entry(
					        opt, br, rc->classbook, ctx);
					q = classwords;
					while (q > 0) {
						classifications[j * stride + (q - 1) +
						                partition_count] =
						        temp % rc->classifications;
						temp /= rc->classifications;
						q--;
					}
				}
			}

			for (i = 0; i < classwords; i++) {
				for (j = 0; j < mask_count; j++) {
					u32 vq_class;
					int vq_book;
					if (masks[j])
						continue;
					vq_class = classifications[j * stride +
					                           partition_count];
					if (vq_class >= rc->classifications)
						ov_throw(&opt->err, OVE_GENERIC,
						         "Invalid vector quantization classbook: %lu",
						         (unsigned long)vq_class);
					vq_book = rc->books[vq_class * 8 + pass];
					if (vq_book >= 0) {
						CodebookConfig *vq =
						        &opt->setup.codebooks[vq_book];
						u32 vectors;
						u32 q;
						if (vq->vector_lookup_type == 0)
							ov_throw(&opt->err, OVE_GENERIC,
							         "Codebook %d is not suitable for vector lookup, but an audio packet tried to do so",
							         vq_book);
						if (vq->dimensions == 0 ||
						    rc->partition_size % vq->dimensions != 0)
							ov_throw(&opt->err, OVE_GENERIC,
							         "Codebook %d has an invalid vector dimension",
							         vq_book);
						vectors = rc->partition_size /
						          vq->dimensions;
						for (q = 0; q < vectors; q++)
							(void)decode_codebook_entry(
							        opt, br,
							        (unsigned)vq_book,
							        ctx);
					}
				}
				partition_count++;
				if (partition_count >= partitions_to_read)
					break;
			}
		}
	}

	free(classifications);
}

static void parse_audio_packet(VorbisOptimizer *opt, BitReader *br,
                               AudioCtx *ctx, u16 *blocksize_out)
{
	SetupData *s = &opt->setup;
	MappingConfig *mc;
	u16 blocksize;
	unsigned mode_bits;
	u32 mode;
	int no_residue[256];
	size_t mux_index;
	size_t i, j;

	opt->audio_stage = 1;

	mode_bits = ov_ilog((i32)s->mode_count - 1);
	mode = br_read(br, mode_bits);
	audio_on_bits(ctx, mode, mode_bits);
	if (mode >= s->mode_count)
		ov_throw(&opt->err, OVE_GENERIC,
		         "An audio packet is encoded with mode %lu, which was not defined",
		         (unsigned long)mode);

	blocksize = s->modes[mode].big_block ? opt->id.big_blocksize
	                                     : opt->id.small_blocksize;
	if (s->modes[mode].big_block) {
		u32 f;
		f = br_read(br, 1);
		audio_on_bits(ctx, f, 1);
		f = br_read(br, 1);
		audio_on_bits(ctx, f, 1);
	}
	*blocksize_out = blocksize;
	opt->audio_blocksize = blocksize;
	opt->audio_blocksize_valid = 1;

	opt->audio_stage = 2;

	mc = &s->mappings[s->modes[mode].mapping_number];
	for (mux_index = 0; mux_index < mc->mapping_mux_count; mux_index++) {
		unsigned submap = mc->mapping_mux[mux_index];
		unsigned floor_number =
		        mc->floor_and_residue_mappings[submap].floor_number;
		int energy;
		energy = process_floor1(opt, br, &s->floors[floor_number], ctx);
		no_residue[mux_index] = !energy;
	}

	for (i = 0; i < mc->channel_mapping_count; i++) {
		unsigned mag = mc->channel_mappings[i].magnitude_channel;
		unsigned ang = mc->channel_mappings[i].angle_channel;
		int v = no_residue[mag] && no_residue[ang];
		no_residue[mag] = v;
		no_residue[ang] = v;
	}

	for (i = 0; i < mc->floor_and_residue_mapping_count; i++) {
		int masks[256];
		size_t mask_count = 0;
		int all_masked = 1;
		unsigned residue_number =
		        mc->floor_and_residue_mappings[i].residue_number;

		for (j = 0; j < mc->mapping_mux_count; j++) {
			if ((size_t)mc->mapping_mux[j] == i) {
				int d = no_residue[j];
				masks[mask_count++] = d;
				all_masked = all_masked && d;
			}
		}
		if (all_masked)
			continue;
		process_residue(opt, br, &s->residues[residue_number],
		                masks, mask_count, blocksize, ctx);
	}

	opt->audio_stage = 0;
}

/* ------------------------------------------------------------------ */
/* Optimal Huffman codeword length computation                         */
/* ------------------------------------------------------------------ */

static U64 freq_get(VorbisCodebook *c, size_t *map, size_t i)
{
	return c->freq_len[map[i]];
}

static void freq_set(VorbisCodebook *c, size_t *map, size_t i, U64 v)
{
	c->freq_len[map[i]] = v;
}

static void merge_sort_map(size_t *map, size_t *tmp, size_t n, U64 *freq)
{
	size_t width;
	size_t i;

	for (width = 1; width < n; width *= 2) {
		for (i = 0; i < n; i += 2 * width) {
			size_t left = i;
			size_t mid = i + width < n ? i + width : n;
			size_t right = i + 2 * width < n ? i + 2 * width : n;
			size_t a = left, b = mid, k = left;

			while (a < mid && b < right) {
				if (u64_cmp(freq[map[b]], freq[map[a]]) > 0)
					tmp[k++] = map[b++];
				else
					tmp[k++] = map[a++];
			}
			while (a < mid)
				tmp[k++] = map[a++];
			while (b < right)
				tmp[k++] = map[b++];
		}
		memcpy(map, tmp, n * sizeof(size_t));
	}
}

static void compute_optimal_lengths(VorbisCodebook *c)
{
	size_t n, used = 0, i;
	size_t *map, *tmp;
	long leaf, root;
	long next;
	U64 zero = u64_from_u32(0);
	u32 depth;
	long avail;
	long used_nodes;

	if (!c->recording)
		return;
	c->recording = 0;
	n = c->n;
	if (n == 0)
		return;

	for (i = 0; i < n; i++) {
		if (!u64_is_zero(c->freq_len[i]))
			used++;
	}
	if (used == 0)
		return;
	if (used == 1) {
		for (i = 0; i < n; i++) {
			if (!u64_is_zero(c->freq_len[i])) {
				c->freq_len[i] = u64_from_u32(1);
				break;
			}
		}
		return;
	}

	map = (size_t *)ov_malloc(used * sizeof(size_t));
	tmp = (size_t *)ov_malloc(used * sizeof(size_t));
	used = 0;
	for (i = 0; i < n; i++) {
		if (!u64_is_zero(c->freq_len[i]))
			map[used++] = i;
	}
	merge_sort_map(map, tmp, used, c->freq_len);
	free(tmp);

	/* First phase of the in-place algorithm from Moffat (2019). */
	leaf = (long)used - 1;
	root = (long)used - 1;
	for (next = (long)used - 1; next >= 1; next--) {
		U64 first;
		if (leaf < 0 ||
		    (root > next &&
		     u64_cmp(freq_get(c, map, (size_t)root),
		             freq_get(c, map, (size_t)leaf)) < 0)) {
			first = freq_get(c, map, (size_t)root);
			freq_set(c, map, (size_t)next, first);
			freq_set(c, map, (size_t)root,
			         u64_from_u32((u32)next));
			root--;
		} else {
			first = freq_get(c, map, (size_t)leaf);
			freq_set(c, map, (size_t)next, first);
			leaf--;
		}

		if (leaf < 0 ||
		    (root > next &&
		     u64_cmp(freq_get(c, map, (size_t)root),
		             freq_get(c, map, (size_t)leaf)) < 0)) {
			freq_set(c, map, (size_t)next,
			         u64_add(freq_get(c, map, (size_t)next),
			                 freq_get(c, map, (size_t)root)));
			freq_set(c, map, (size_t)root,
			         u64_from_u32((u32)next));
			root--;
		} else {
			freq_set(c, map, (size_t)next,
			         u64_add(freq_get(c, map, (size_t)next),
			                 freq_get(c, map, (size_t)leaf)));
			leaf--;
		}
	}

	/* Second phase */
	freq_set(c, map, 1, zero);
	for (next = 2; next < (long)used; next++) {
		u32 idx = u64_to_u32(freq_get(c, map, (size_t)next));
		freq_set(c, map, (size_t)next,
		         u64_add_u32(freq_get(c, map, (size_t)idx), 1));
	}

	/* Third phase */
	avail = 1;
	used_nodes = 0;
	depth = 0;
	root = 1;
	next = 0;
	while (avail > 0) {
		while (root < (long)used &&
		       u64_cmp(freq_get(c, map, (size_t)root),
		               u64_from_u32(depth)) == 0) {
			used_nodes++;
			root++;
		}
		while (avail > used_nodes) {
			if (next >= (long)used)
				break;
			freq_set(c, map, (size_t)next,
			         u64_from_u32(depth));
			next++;
			avail--;
		}
		avail = 2 * used_nodes;
		depth++;
		used_nodes = 0;
	}

	free(map);
}

/* ------------------------------------------------------------------ */
/* Codebook entry suffix truncation                                    */
/* ------------------------------------------------------------------ */

static void truncate_unused_codebook_entries(VorbisOptimizer *opt)
{
	SetupData *s = &opt->setup;
	u32 *min_entries;
	size_t i;

	min_entries = (u32 *)ov_calloc(s->codebook_count + 1, sizeof(u32));
	for (i = 0; i < s->residue_count; i++) {
		ResidueConfig *rc = &s->residues[i];
		u32 need = ov_saturating_pow(
		        rc->classifications,
		        s->codebooks[rc->classbook].dimensions);
		if (need > min_entries[rc->classbook])
			min_entries[rc->classbook] = need;
	}

	for (i = 0; i < s->codebook_count; i++) {
		CodebookConfig *cc = &s->codebooks[i];
		VorbisCodebook *c = &cc->codebook;
		u32 new_count = 0;
		size_t last = c->n;
		size_t new_mult;

		while (last > 0 && u64_is_zero(c->freq_len[last - 1]))
			last--;
		new_count = (u32)last;
		if (new_count < min_entries[i])
			new_count = min_entries[i];

		if (cc->vector_lookup_type == 1 && new_count < cc->entry_count) {
			u32 min_lookup = ov_saturating_pow(
			        ov_lookup1_values(cc->entry_count, cc->dimensions),
			        cc->dimensions);
			if (new_count < min_lookup)
				new_count = min_lookup;
		}

		switch (cc->vector_lookup_type) {
		case 1:
			new_mult = (size_t)ov_lookup1_values(new_count,
			                                     cc->dimensions);
			break;
		case 2:
			new_mult = (size_t)new_count *
			           (size_t)cc->dimensions;
			break;
		default:
			new_mult = 0;
			break;
		}

		cc->entry_count = new_count;
		c->n = new_count;
		if (new_mult > cc->multiplicand_count)
			new_mult = cc->multiplicand_count;
		cc->multiplicand_count = new_mult;
	}

	free(min_entries);
}

/* ------------------------------------------------------------------ */
/* Setup header rewriting                                              */
/* ------------------------------------------------------------------ */

static void write_setup(VorbisOptimizer *opt, Buf *out)
{
	SetupData *s = &opt->setup;
	BitWriter bw;
	size_t i, j;

	truncate_unused_codebook_entries(opt);

	buf_append(out, "\x05vorbis", 7);
	buf_push(out, (u8)(s->codebook_count - 1));
	bw_init(&bw, out);

	for (i = 0; i < s->codebook_count; i++) {
		CodebookConfig *cc = &s->codebooks[i];
		VorbisCodebook *c = &cc->codebook;
		size_t n;
		u8 *lengths;
		int has_unused;
		int sorted;
		int use_ordered;
		size_t q;
		u32 processed;

		compute_optimal_lengths(c);
		n = c->n;
		lengths = (u8 *)ov_malloc((n ? n : 1) * sizeof(u8));
		for (q = 0; q < n; q++) {
			u32 len = u64_to_u32(c->freq_len[q]);
			if (len > 32)
				ov_throw(&opt->err, OVE_GENERIC,
				         "A codeword length exceeded the 32 bits limit");
			lengths[q] = (u8)len;
		}

		bw_write(&bw, 0x564342u, 24);
		bw_write(&bw, (u32)cc->dimensions, 16);
		bw_write(&bw, cc->entry_count, 24);

		has_unused = (n > 0 && lengths[0] == 0);
		sorted = 1;
		for (q = 1; q < n; q++) {
			if (lengths[q - 1] == 0 || lengths[q] == 0)
				has_unused = 1;
			if (!(lengths[q - 1] > lengths[q]))
				sorted = 0;
		}
		use_ordered = sorted && !has_unused && n > 0;
		bw_write_flag(&bw, use_ordered);

		if (use_ordered) {
			bw_write(&bw, (u32)(lengths[0] - 1), 5);
			processed = 0;
			q = 0;
			while (q < n) {
				size_t run_start = q;
				u32 run_len;
				u32 width;
				while (q < n && lengths[q] == lengths[run_start])
					q++;
				run_len = (u32)(q - run_start);
				width = ov_ilog((i32)(cc->entry_count - processed));
				bw_write(&bw, run_len, width);
				processed += run_len;
			}
		} else {
			bw_write_flag(&bw, has_unused);
			if (has_unused) {
				for (q = 0; q < n; q++) {
					int used = lengths[q] != 0;
					bw_write_flag(&bw, used);
					if (used)
						bw_write(&bw, (u32)(lengths[q] - 1), 5);
				}
			} else {
				for (q = 0; q < n; q++)
					bw_write(&bw, (u32)(lengths[q] - 1), 5);
			}
		}

		bw_write(&bw, cc->vector_lookup_type, 4);
		if (cc->vector_lookup_type != 0) {
			bw_write(&bw, cc->minimum_value_word, 32);
			bw_write(&bw, cc->delta_value_word, 32);
			bw_write(&bw, (u32)cc->value_bits - 1, 4);
			bw_write_flag(&bw, cc->sequence_flag);
			for (q = 0; q < cc->multiplicand_count; q++)
				bw_write(&bw, cc->multiplicands[q],
				         cc->value_bits);
		}

		/* Compute the codewords that will be used to rewrite audio
		 * packets. */
		c->codewords = (HCodeword *)ov_calloc((n ? n : 1),
		                                      sizeof(HCodeword));
		{
			HTree tmp;
			ht_build_codewords(&tmp, lengths, n, c->codewords,
			                   &opt->err);
			ht_free(&tmp);
		}
		free(lengths);
	}

	/* Time domain transforms: write the minimum amount of data. */
	bw_write(&bw, 0, 6);
	bw_write(&bw, 0, 16);

	/* Floor configurations */
	bw_write(&bw, (u32)(s->floor_count - 1), 6);
	for (i = 0; i < s->floor_count; i++) {
		FloorConfig *fc = &s->floors[i];
		bw_write(&bw, 1, 16);
		bw_write(&bw, (u32)fc->partition_count, 5);
		for (j = 0; j < fc->partition_count; j++)
			bw_write(&bw, fc->partition_class_list[j], 4);
		for (j = 0; j < fc->class_count; j++) {
			u32 subclass = fc->class_subclasses[j];
			u32 book_count = 1u << subclass;
			u32 k;
			bw_write(&bw, (u32)fc->class_dimensions[j] - 1, 3);
			bw_write(&bw, subclass, 2);
			if (fc->class_masterbooks[j] >= 0)
				bw_write(&bw, (u32)fc->class_masterbooks[j], 8);
			for (k = 0; k < book_count; k++) {
				int book = fc->subclass_books[j][k];
				bw_write(&bw, book >= 0 ? (u32)(book + 1) : 0, 8);
			}
		}
		bw_write(&bw, (u32)fc->multiplier - 1, 2);
		bw_write(&bw, fc->range_bits, 4);
		for (j = 0; j < fc->x_count; j++)
			bw_write(&bw, fc->x_list[j], fc->range_bits);
	}

	/* Residue configurations */
	bw_write(&bw, (u32)(s->residue_count - 1), 6);
	for (i = 0; i < s->residue_count; i++) {
		ResidueConfig *rc = &s->residues[i];
		u32 c;
		bw_write(&bw, rc->type, 16);
		bw_write(&bw, rc->begin, 24);
		bw_write(&bw, rc->end, 24);
		bw_write(&bw, rc->partition_size - 1, 24);
		bw_write(&bw, (u32)rc->classifications - 1, 6);
		bw_write(&bw, rc->classbook, 8);
		for (c = 0; c < rc->classifications; c++) {
			u32 mask = 0;
			u32 bit;
			u32 high;
			for (bit = 0; bit < 8; bit++) {
				if (rc->books[c * 8 + bit] >= 0)
					mask |= 1u << bit;
			}
			high = (mask & 0xF8u) >> 3;
			bw_write(&bw, mask, 3);
			bw_write_flag(&bw, high != 0);
			if (high != 0)
				bw_write(&bw, high, 5);
		}
		for (c = 0; c < rc->classifications; c++) {
			u32 bit;
			for (bit = 0; bit < 8; bit++) {
				int book = rc->books[c * 8 + bit];
				if (book >= 0)
					bw_write(&bw, (u32)book, 8);
			}
		}
	}

	/* Mapping configurations */
	bw_write(&bw, (u32)(s->mapping_count - 1), 6);
	for (i = 0; i < s->mapping_count; i++) {
		MappingConfig *mc = &s->mappings[i];
		u32 submap_count = (u32)mc->floor_and_residue_mapping_count;
		u32 submap_minus_one = submap_count - 1;
		size_t k;

		bw_write(&bw, 0, 16);
		bw_write_flag(&bw, submap_minus_one != 0);
		if (submap_minus_one != 0)
			bw_write(&bw, submap_minus_one, 4);
		bw_write_flag(&bw, mc->channel_mapping_count != 0);
		if (mc->channel_mapping_count != 0) {
			u32 width;

			bw_write(&bw, (u32)mc->channel_mapping_count - 1, 8);
			width = ov_ilog((i32)mc->mapping_mux_count - 1);
			for (k = 0; k < mc->channel_mapping_count; k++) {
				bw_write(&bw, mc->channel_mappings[k].magnitude_channel,
				         width);
				bw_write(&bw, mc->channel_mappings[k].angle_channel,
				         width);
			}
		}
		bw_write(&bw, 0, 2);
		if (submap_minus_one > 0) {
			for (k = 0; k < mc->mapping_mux_count; k++)
				bw_write(&bw, mc->mapping_mux[k], 4);
		}
		for (k = 0; k < mc->floor_and_residue_mapping_count; k++) {
			bw_write(&bw, 0, 8);
			bw_write(&bw,
			         mc->floor_and_residue_mappings[k].floor_number, 8);
			bw_write(&bw,
			         mc->floor_and_residue_mappings[k].residue_number, 8);
		}
	}

	/* Modes */
	bw_write(&bw, (u32)(s->mode_count - 1), 6);
	for (i = 0; i < s->mode_count; i++) {
		bw_write_flag(&bw, s->modes[i].big_block);
		bw_write(&bw, 0, 16);
		bw_write(&bw, 0, 16);
		bw_write(&bw, s->modes[i].mapping_number, 8);
	}

	bw_write_flag(&bw, 1);
	bw_finalize(&bw);
	opt->codewords_ready = 1;
}

/* ------------------------------------------------------------------ */
/* Packet rewriting                                                    */
/* ------------------------------------------------------------------ */

static void rewrite_identification(const u8 *packet, size_t len, Buf *out)
{
	size_t copy_len = len < 30 ? len : 30;
	buf_clear(out);
	buf_append(out, packet, copy_len);
	if (copy_len >= 30)
		out->data[29] = 1;
}

static void rewrite_comment(VorbisOptimizer *opt, Buf *out)
{
	CommentData *c = &opt->comment;
	size_t i;

	buf_clear(out);
	buf_append(out, "\x03vorbis", 7);
	wr_u32_le(out, (u32)c->vendor_len);
	if (c->vendor_len)
		buf_append(out, c->vendor, c->vendor_len);
	wr_u32_le(out, (u32)c->comment_count);
	for (i = 0; i < c->comment_count; i++) {
		wr_u32_le(out, (u32)c->comment_lens[i]);
		buf_append(out, c->comments[i], c->comment_lens[i]);
	}
	buf_push(out, 1);
}

static void rewrite_audio(VorbisOptimizer *opt, const u8 *packet, size_t len,
                          Buf *out, int *keep, int *has_bs, u16 *bs)
{
	BitReader br;
	AudioCtx ctx;
	u16 blocksize = 0;

	buf_clear(out);
	br_init(&br, packet, len, &opt->err);
	ctx.opt = opt;
	ctx.rewrite = 1;

	opt->audio_stage = 0;
	{
		u32 type = br_read(&br, 1);
		bw_write(&opt->rewrite_bw, type, 1);
	}
	parse_audio_packet(opt, &br, &ctx, &blocksize);
	bw_finalize(&opt->rewrite_bw);
	*keep = 1;
	*has_bs = 1;
	*bs = blocksize;
}

/* ------------------------------------------------------------------ */
/* Public analyze / rewrite entry points                               */
/* ------------------------------------------------------------------ */

int optimizer_analyze(VorbisOptimizer *opt, const u8 *packet, size_t len,
                      int *is_audio, u16 *blocksize)
{
	*is_audio = 0;
	*blocksize = 0;

	if (setjmp(opt->err.jb)) {
		if (opt->err.code == OVE_EOF &&
		    opt->state == OV_STATE_AUDIO_ANALYZE) {
			if (opt->audio_stage == 1) {
				*is_audio = 0;
				return 0;
			}
			if (opt->audio_stage == 2) {
				*is_audio = 1;
				*blocksize = opt->audio_blocksize;
				return 0;
			}
			*is_audio = 0;
			return 0;
		}
		return opt->err.code;
	}

	if (opt->state == OV_STATE_COMMENT_PARSE) {
		analyze_comment(opt, packet, len);
		return 0;
	}
	if (opt->state == OV_STATE_SETUP_PARSE) {
		parse_setup(opt, packet, len);
		return 0;
	}
	if (opt->state == OV_STATE_AUDIO_ANALYZE) {
		BitReader br;
		AudioCtx ctx;

		opt->audio_stage = 0;
		opt->audio_blocksize_valid = 0;
		br_init(&br, packet, len, &opt->err);
		ctx.opt = opt;
		ctx.rewrite = 0;

		{
			u32 type = br_read(&br, 1);
			if (type != OV_PACKET_AUDIO) {
				if (type == OV_PACKET_IDENTIFICATION ||
				    type == OV_PACKET_COMMENT ||
				    type == OV_PACKET_SETUP)
					ov_throw(&opt->err,
					         OVE_UNEXPECTED_PACKET_TYPE,
					         "Unexpected Vorbis I packet type: got %s, expected audio packet",
					         packet_type_name((int)type));
				ov_throw(&opt->err, OVE_INVALID_PACKET_TYPE,
				         "Invalid Vorbis I packet type: %lu",
				         (unsigned long)type);
			}
		}

		parse_audio_packet(opt, &br, &ctx, blocksize);
		*is_audio = 1;
		return 0;
	}

	return 0;
}

int optimizer_rewrite(VorbisOptimizer *opt, const u8 *packet, size_t len,
                      size_t packet_number, Buf *out, int *keep,
                      int *has_blocksize, u16 *blocksize)
{
	*keep = 0;
	*has_blocksize = 0;
	*blocksize = 0;

	if (setjmp(opt->err.jb)) {
		if (opt->err.code == OVE_EOF && packet_number >= 3) {
			if (opt->audio_stage == 2) {
				bw_finalize(&opt->rewrite_bw);
				*keep = 1;
				*has_blocksize = 1;
				*blocksize = opt->audio_blocksize;
				return 0;
			}
			*keep = 0;
			return 0;
		}
		return opt->err.code;
	}

	if (packet_number == 0) {
		rewrite_identification(packet, len, out);
		*keep = 1;
	} else if (packet_number == 1) {
		rewrite_comment(opt, out);
		*keep = 1;
	} else if (packet_number == 2) {
		buf_clear(out);
		write_setup(opt, out);
		*keep = 1;
	} else {
		bw_init(&opt->rewrite_bw, out);
		rewrite_audio(opt, packet, len, out, keep, has_blocksize,
		              blocksize);
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Memory cleanup                                                      */
/* ------------------------------------------------------------------ */

static void comment_data_free(CommentData *c)
{
	size_t i;
	free(c->vendor);
	for (i = 0; i < c->comment_count; i++)
		free(c->comments[i]);
	free(c->comments);
	free(c->comment_lens);
	memset(c, 0, sizeof(*c));
}

void setup_data_free(SetupData *s)
{
	size_t i, j;

	for (i = 0; i < s->codebook_count; i++) {
		CodebookConfig *cc = &s->codebooks[i];
		ht_free(&cc->codebook.tree);
		free(cc->codebook.freq_len);
		free(cc->codebook.codewords);
		free(cc->multiplicands);
	}
	free(s->codebooks);

	for (i = 0; i < s->floor_count; i++) {
		FloorConfig *fc = &s->floors[i];
		free(fc->partition_class_list);
		free(fc->class_dimensions);
		free(fc->class_subclasses);
		free(fc->class_masterbooks);
		for (j = 0; j < fc->class_count; j++)
			free(fc->subclass_books[j]);
		free(fc->subclass_books);
		free(fc->x_list);
	}
	free(s->floors);

	for (i = 0; i < s->residue_count; i++)
		free(s->residues[i].books);
	free(s->residues);

	for (i = 0; i < s->mapping_count; i++) {
		free(s->mappings[i].channel_mappings);
		free(s->mappings[i].mapping_mux);
		free(s->mappings[i].floor_and_residue_mappings);
	}
	free(s->mappings);
	free(s->modes);
	memset(s, 0, sizeof(*s));
}

void optimizer_free(VorbisOptimizer *opt)
{
	setup_data_free(&opt->setup);
	comment_data_free(&opt->comment);
}
