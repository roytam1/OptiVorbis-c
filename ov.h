/*
 * OptiVorbis-c89: a functional equivalent clone of OptiVorbis in C89.
 *
 * Lossless, format-preserving optimization and repair of Ogg Vorbis streams.
 * This header declares all shared data structures and helper functions.
 */
#ifndef OV_H
#define OV_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <limits.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed int i32;

/* This implementation assumes the conventional 8/16/32-bit widths. */
typedef char ov_require_8_bit_bytes[(CHAR_BIT == 8) ? 1 : -1];
typedef char ov_require_16_bit_shorts[(sizeof(u16) == 2) ? 1 : -1];
typedef char ov_require_32_bit_ints[(sizeof(u32) == 4) ? 1 : -1];

#define OV_VERSION_TAG "OptiVorbis v0.3.2"
#define OV_SHORT_VERSION_TAG "OV v0.3.2"

/* ------------------------------------------------------------------ */
/* 64-bit integers made of two 32-bit halves (C89 has no 64-bit type) */
/* ------------------------------------------------------------------ */

typedef struct {
	u32 hi;
	u32 lo;
} U64;

U64 u64_from_u32(u32 v);
U64 u64_from_size(size_t v);
int u64_is_zero(U64 a);
int u64_cmp(U64 a, U64 b);
U64 u64_add(U64 a, U64 b);
U64 u64_add_u32(U64 a, u32 v);
U64 u64_add_sat(U64 a, U64 b);
U64 u64_mul_u32(u32 a, u32 b);
u32 u64_to_u32_sat(U64 a);
u32 u64_to_u32(U64 a);
size_t u64_to_size_sat(U64 a);

/* Signed 64-bit integers, two's complement, stored in U64. */
typedef U64 I64;
I64 i64_from_i32(i32 v);
I64 i64_from_u64_bits(U64 v);
U64 i64_to_u64_bits(I64 v);
int i64_cmp(I64 a, I64 b);
I64 i64_add(I64 a, I64 b);
I64 i64_add_u32(I64 a, u32 v);
I64 i64_sub(I64 a, I64 b);
I64 i64_sat_sub(I64 a, I64 b);
int i64_is_zero(I64 a);
I64 i64_neg(I64 a);

/* ------------------------------------------------------------------ */
/* Byte buffers                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
	u8 *data;
	size_t len;
	size_t cap;
} Buf;

void buf_init(Buf *b);
void buf_free(Buf *b);
void buf_clear(Buf *b);
void buf_reserve(Buf *b, size_t extra);
void buf_push(Buf *b, u8 v);
void buf_append(Buf *b, const void *data, size_t len);
void buf_append_zeros(Buf *b, size_t len);
void buf_append_u32_le(Buf *b, u32 v);
void buf_truncate(Buf *b, size_t len);

void *ov_malloc(size_t n);
void *ov_calloc(size_t n, size_t size);
void *ov_realloc(void *p, size_t n);
char *ov_strdup(const char *s);

/* ------------------------------------------------------------------ */
/* Error handling and logging                                          */
/* ------------------------------------------------------------------ */

/* Error codes used to classify optimizer failures. */
#define OVE_OK 0
#define OVE_TOO_SMALL_PACKET 1
#define OVE_UNEXPECTED_PACKET_TYPE 2
#define OVE_INVALID_PACKET_TYPE 3
#define OVE_INVALID_PATTERN 4
#define OVE_GENERIC 5
#define OVE_EOF 6
#define OVE_IO 7

typedef struct {
	jmp_buf jb;
	int code;
	char msg[512];
} OVErr;

extern int ov_verbosity;

void ov_throw(OVErr *err, int code, const char *fmt, ...);
void ov_fail_remux(const char *fmt, ...);
void ov_fatal_alloc(void);

void ov_log_error(const char *fmt, ...);
void ov_log_warn(const char *fmt, ...);
void ov_log_info(const char *fmt, ...);
void ov_log_debug(const char *fmt, ...);

/* ------------------------------------------------------------------ */
/* Vorbis helpers                                                      */
/* ------------------------------------------------------------------ */

unsigned ov_ilog(i32 n);
u32 ov_lookup1_values(u32 entries, u16 dimensions);
u32 ov_saturating_pow(u32 base, u32 exp);

/* ------------------------------------------------------------------ */
/* Bit packing                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
	const u8 *data;
	size_t len;
	size_t pos;
	u8 last;
	u8 remaining;
	OVErr *err;
} BitReader;

void br_init(BitReader *br, const u8 *data, size_t len, OVErr *err);
int br_try_read(BitReader *br, unsigned width, u32 *value);
u32 br_read(BitReader *br, unsigned width);
int br_read_flag(BitReader *br);
size_t br_bits_read(const BitReader *br);

typedef struct {
	Buf *out;
	u8 byte;
	u8 bits;
} BitWriter;

void bw_init(BitWriter *bw, Buf *out);
void bw_write(BitWriter *bw, u32 value, unsigned width);
void bw_write_flag(BitWriter *bw, int flag);
void bw_finalize(BitWriter *bw);

/* ------------------------------------------------------------------ */
/* Huffman trees                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	int left;
	int right;
	int entry; /* -1 means none */
} HNode;

typedef struct {
	HNode *nodes;
	size_t count;
	size_t cap;
	int root;
} HTree;

typedef struct {
	u32 code;
	u8 len; /* 0 means unused entry */
} HCodeword;

void ht_init(HTree *t);
void ht_free(HTree *t);
int ht_build(HTree *t, const u8 *lengths, size_t n, OVErr *err);
int ht_build_codewords(HTree *t, const u8 *lengths, size_t n,
                       HCodeword *out, OVErr *err);
int ht_decode_entry(HTree *t, BitReader *br);

/* ------------------------------------------------------------------ */
/* Ogg container                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	u8 *data;
	size_t len;
	u32 serial;
	int first_in_stream;
	int last_in_stream;
	int last_in_page;
	U64 absgp_page;
	u32 checksum_page;
} Packet;

typedef struct {
	u32 serial;
	Buf pending;
	int seen;
	int prev_ended_with_continued;
} OggStream;

#define OGG_MAX_PAGE_PACKETS 255

typedef struct {
	Packet packets[OGG_MAX_PAGE_PACKETS];
	size_t count;
	size_t next;
} PacketBatch;

typedef struct {
	const u8 *data;
	size_t len;
	size_t pos;
	int verify_checksum;
	OggStream *streams;
	size_t stream_count;
	size_t stream_cap;
	PacketBatch batch;
	int eof;
} OggReader;

void ogg_reader_init(OggReader *r, const u8 *data, size_t len,
                     int verify_checksum);
void ogg_reader_free(OggReader *r);
int ogg_reader_next(OggReader *r, Packet *out);

u32 ogg_crc32_update(u32 cur, const u8 *data, size_t len);

typedef struct {
	Buf data;
	size_t *packet_offsets;
	size_t *packet_lens;
	U64 *packet_gps;
	size_t packet_count;
	size_t packet_cap;
	u8 lacing[255];
	u32 segment_count;
	int first_page;
	u32 sequence;
	int cont_start_valid;
	size_t cont_start;
	int overflow_valid;
	size_t overflow_offset;
	int last_page_written;
} PageWriter;

void page_writer_init(PageWriter *w);
void page_writer_free(PageWriter *w);
void page_writer_write_packet(PageWriter *w, Buf *out, const u8 *data,
                              size_t len, u32 serial, int end_stream,
                              int end_page, I64 granule);

/* ------------------------------------------------------------------ */
/* Vorbis stream optimizer                                             */
/* ------------------------------------------------------------------ */

enum {
	OV_PACKET_AUDIO = 0,
	OV_PACKET_IDENTIFICATION = 1,
	OV_PACKET_COMMENT = 3,
	OV_PACKET_SETUP = 5
};

typedef struct {
	u16 number;
	HTree tree;
	U64 *freq_len;
	size_t n;
	int recording;
	HCodeword *codewords;
} VorbisCodebook;

typedef struct {
	VorbisCodebook codebook;
	u32 entry_count;
	u16 dimensions;
	u8 vector_lookup_type; /* 0 none, 1 implicit, 2 explicit */
	u32 minimum_value_word;
	u32 delta_value_word;
	u16 *multiplicands;
	size_t multiplicand_count;
	u8 value_bits;
	int sequence_flag;
} CodebookConfig;

typedef struct {
	u8 multiplier;
	u8 range_bits;
	u8 *partition_class_list;
	size_t partition_count;
	u8 *class_dimensions;
	u8 *class_subclasses;
	int *class_masterbooks;
	int **subclass_books;
	size_t class_count;
	u16 *x_list;
	size_t x_count;
} FloorConfig;

typedef struct {
	u16 type;
	u32 begin;
	u32 end;
	u32 partition_size;
	u8 classifications;
	u8 classbook;
	int *books; /* classifications * 8 entries, -1 means unused */
} ResidueConfig;

typedef struct {
	u8 magnitude_channel;
	u8 angle_channel;
} ChannelMapping;

typedef struct {
	u8 floor_number;
	u8 residue_number;
} FloorResidueMapping;

typedef struct {
	ChannelMapping *channel_mappings;
	size_t channel_mapping_count;
	u8 *mapping_mux;
	size_t mapping_mux_count;
	FloorResidueMapping *floor_and_residue_mappings;
	size_t floor_and_residue_mapping_count;
} MappingConfig;

typedef struct {
	int big_block;
	u8 mapping_number;
} Mode;

typedef struct {
	CodebookConfig *codebooks;
	size_t codebook_count;
	FloorConfig *floors;
	size_t floor_count;
	ResidueConfig *residues;
	size_t residue_count;
	MappingConfig *mappings;
	size_t mapping_count;
	Mode *modes;
	size_t mode_count;
} SetupData;

typedef struct {
	u8 *vendor;
	size_t vendor_len;
	int vendor_present;
	u8 **comments;
	size_t *comment_lens;
	size_t comment_count;
} CommentData;

typedef struct {
	u8 channels;
	u32 sampling_frequency;
	i32 maximum_bitrate;
	i32 nominal_bitrate;
	i32 minimum_bitrate;
	u16 small_blocksize;
	u16 big_blocksize;
} IdData;

enum {
	OV_VENDOR_COPY = 0,
	OV_VENDOR_REPLACE = 1,
	OV_VENDOR_APPEND_TAG = 2,
	OV_VENDOR_APPEND_SHORT_TAG = 3,
	OV_VENDOR_EMPTY = 4
};

enum {
	OV_COMMENTS_COPY = 0,
	OV_COMMENTS_DELETE = 1
};

typedef struct {
	int vendor_string_action;
	int comment_fields_action;
} OptimizerSettings;

typedef struct {
	OVErr err;
	IdData id;
	SetupData setup;
	CommentData comment;
	OptimizerSettings settings;
	int state;

	/* Audio parsing stage: 0 none, 1 first part, 2 second part. */
	int audio_stage;
	u16 audio_blocksize;
	int audio_blocksize_valid;

	/* Rewrite bookkeeping. */
	BitWriter rewrite_bw;
	int codewords_ready;
} VorbisOptimizer;

enum {
	OV_STATE_COMMENT_PARSE = 0,
	OV_STATE_SETUP_PARSE = 1,
	OV_STATE_AUDIO_ANALYZE = 2,
	OV_STATE_REWRITE = 3
};

void optimizer_settings_default(OptimizerSettings *s);

/* Returns 0 on success. On failure returns an error code and fills opt->err. */
int optimizer_init(VorbisOptimizer *opt, const u8 *id_packet, size_t len,
                   const OptimizerSettings *settings);
void optimizer_free(VorbisOptimizer *opt);

/* Analyze one packet. On success sets *is_audio_packet and *blocksize.
 * is_audio_packet is true for packets a decoder would decode and output. */
int optimizer_analyze(VorbisOptimizer *opt, const u8 *packet, size_t len,
                      int *is_audio_packet, u16 *blocksize);

/* Rewrite one packet. packet_number is the 0-based index of kept packets
 * (0 identification, 1 comment, 2 setup, 3+ audio). On success *keep tells
 * whether the packet is to be written, and out holds its data. */
int optimizer_rewrite(VorbisOptimizer *opt, const u8 *packet, size_t len,
                      size_t packet_number, Buf *out, int *keep,
                      int *has_blocksize, u16 *blocksize);

void setup_data_free(SetupData *setup);

#endif
