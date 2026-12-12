/* Command-line interface and Ogg-to-Ogg remuxer for OptiVorbis-c89. */
#include "ov.h"
#include <errno.h>
#include <time.h>
#include <stdarg.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

/* ------------------------------------------------------------------ */
/* Settings and stream state                                          */
/* ------------------------------------------------------------------ */

typedef struct {
	int randomize_stream_serials;
	u32 first_stream_serial_offset;
	int ignore_start_sample_offset;
	int error_on_no_vorbis_streams;
	int verify_ogg_page_checksums;
} RemuxSettings;

typedef struct {
	int has_last_gp;
	I64 last_gp;
	int has_last_bs;
	u16 last_bs;
	int has_start_offset;
	I64 start_offset;
} GranuleState;

typedef struct {
	u32 serial;
	VorbisOptimizer opt;
	size_t analyzed_count;
	u32 checksum;
	int has_first_audio_info;
	I64 first_audio_gp;
	size_t first_audio_packet_number;
	GranuleState gran;
	PageWriter writer;
	size_t optimized_count;
	size_t vorbis_index;
} StreamState;

static void remux_settings_default(RemuxSettings *s)
{
	s->randomize_stream_serials = 1;
	s->first_stream_serial_offset = 0;
	s->ignore_start_sample_offset = 0;
	s->error_on_no_vorbis_streams = 1;
	s->verify_ogg_page_checksums = 1;
}

static StreamState *stream_find(StreamState *streams, size_t count, u32 serial)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (streams[i].serial == serial)
			return &streams[i];
	}
	return NULL;
}

static StreamState *stream_add(StreamState **streams, size_t *count,
                               size_t *cap, u32 serial)
{
	StreamState *s;

	if (*count >= *cap) {
		size_t ncap = *cap ? *cap * 2 : 4;
		*streams = (StreamState *)ov_realloc(
		        *streams, ncap * sizeof(StreamState));
		*cap = ncap;
	}
	s = &(*streams)[(*count)++];
	memset(s, 0, sizeof(*s));
	s->serial = serial;
	return s;
}

/* ------------------------------------------------------------------ */
/* Granule position computation                                       */
/* ------------------------------------------------------------------ */

static I64 calculate_granule_position(I64 last_gp, u16 last_bs, u16 bs)
{
	u32 amount = ((u32)last_bs + (u32)bs) / 4;
	return i64_add_u32(last_gp, amount);
}

static I64 granule_position_for_packet(int has_bs, u16 bs,
                                       size_t packet_number, U64 page_gp,
                                       int is_last,
                                       const RemuxSettings *rs,
                                       StreamState *ss)
{
	GranuleState *g = &ss->gran;

	(void)has_bs;

	if (packet_number <= 2)
		return i64_from_i32(0);

	if (!g->has_last_gp && !g->has_last_bs &&
	    !ss->has_first_audio_info && packet_number == 3) {
		g->has_last_gp = 1;
		g->last_gp = i64_from_i32(0);
		g->has_last_bs = 1;
		g->last_bs = bs;
		return i64_from_i32(0);
	}

	if (!g->has_last_gp && !g->has_last_bs &&
	    ss->has_first_audio_info && packet_number == 3) {
		if (ss->first_audio_packet_number != packet_number) {
			g->has_last_gp = 1;
			g->last_gp = i64_from_i32(0);
			g->has_last_bs = 1;
			g->last_bs = bs;
			return i64_from_i32(0);
		} else {
			I64 offset = i64_from_u64_bits(page_gp);
			I64 actual = i64_from_i32(0);
			if (!rs->ignore_start_sample_offset)
				actual = offset;
			g->has_start_offset = 1;
			g->start_offset = offset;
			g->has_last_gp = 1;
			g->last_gp = actual;
			g->has_last_bs = 1;
			g->last_bs = bs;
			return actual;
		}
	}

	if (g->has_last_gp && g->has_last_bs &&
	    !ss->has_first_audio_info && packet_number >= 4 && !is_last) {
		I64 calc = calculate_granule_position(g->last_gp, g->last_bs,
		                                      bs);
		g->last_gp = calc;
		g->last_bs = bs;
		return calc;
	}

	if (g->has_last_gp && g->has_last_bs &&
	    ss->has_first_audio_info && packet_number >= 4 && !is_last) {
		if (ss->first_audio_packet_number != packet_number) {
			I64 calc = calculate_granule_position(g->last_gp,
			                                      g->last_bs, bs);
			g->last_gp = calc;
			g->last_bs = bs;
			return calc;
		} else {
			I64 calc = calculate_granule_position(g->last_gp,
			                                      g->last_bs, bs);
			I64 offset = i64_sat_sub(
			        i64_from_u64_bits(page_gp), calc);
			I64 actual = calc;
			if (!rs->ignore_start_sample_offset)
				actual = i64_add(calc, offset);
			g->has_start_offset = 1;
			g->start_offset = offset;
			g->last_gp = actual;
			g->last_bs = bs;
			return actual;
		}
	}

	if (g->has_last_gp && g->has_last_bs && is_last) {
		I64 calc = calculate_granule_position(g->last_gp, g->last_bs,
		                                      bs);
		I64 original = i64_from_u64_bits(page_gp);
		I64 offset = g->has_start_offset ? g->start_offset
		                                 : i64_from_i32(0);
		I64 minimum;
		I64 maximum;

		if (rs->ignore_start_sample_offset) {
			minimum = i64_add_u32(i64_add(g->last_gp, offset), 1);
			maximum = i64_add(calc, offset);
		} else {
			minimum = i64_add_u32(g->last_gp, 1);
			maximum = calc;
		}

		if (i64_cmp(minimum, original) <= 0 &&
		    i64_cmp(original, maximum) <= 0) {
			if (rs->ignore_start_sample_offset)
				return i64_sub(original, offset);
			return original;
		}
		return calc;
	}

	return i64_from_i32(0);
}

/* ------------------------------------------------------------------ */
/* Random stream serials                                              */
/* ------------------------------------------------------------------ */

static u32 xorshift32(u32 *state)
{
	u32 x = *state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

static void random_serials(const RemuxSettings *rs, u32 tweak,
                           u32 *first_serial, u32 *increment)
{
	u8 bytes[5];
	const char *epoch = getenv("SOURCE_DATE_EPOCH");
	u32 seed;

	if (epoch) {
		const char *p = epoch;
		int negative = 0;
		unsigned long value = 0;
		int any = 0;

		if (*p == '-') {
			negative = 1;
			p++;
		} else if (*p == '+') {
			p++;
		}
		while (*p >= '0' && *p <= '9') {
			value = value * 10 + (unsigned long)(*p - '0');
			any = 1;
			p++;
		}
		if (!any || *p != '\0')
			ov_fail_remux("The SOURCE_DATE_EPOCH environment variable is set, but its value is invalid");
		seed = (u32)value;
		if (negative)
			seed = (u32)(0u - seed);
		seed ^= tweak;
	} else {
		seed = (u32)time(NULL) ^ (u32)clock() ^ (u32)(size_t)&bytes;
		seed ^= tweak;
	}
	if (seed == 0)
		seed = 0x9E3779B9u;

	{
		u32 a = xorshift32(&seed);
		u32 b = xorshift32(&seed);
		bytes[0] = (u8)(a & 0xFF);
		bytes[1] = (u8)((a >> 8) & 0xFF);
		bytes[2] = (u8)((a >> 16) & 0xFF);
		bytes[3] = (u8)((a >> 24) & 0xFF);
		bytes[4] = (u8)(b & 0xFF);
	}
	*first_serial = ((u32)bytes[0] | ((u32)bytes[1] << 8) |
	                 ((u32)bytes[2] << 16) | ((u32)bytes[3] << 24)) +
	                rs->first_stream_serial_offset;
	*increment = 1 + (2u * (u32)bytes[4]) % 32u;
}

/* ------------------------------------------------------------------ */
/* Remuxing                                                           */
/* ------------------------------------------------------------------ */

static void remux(const u8 *input, size_t input_len, const RemuxSettings *rs,
                  const OptimizerSettings *os, Buf *output)
{
	OggReader reader;
	StreamState *streams = NULL;
	size_t stream_count = 0;
	size_t stream_cap = 0;
	int reading_vorbis_stream = 0;
	int vorbis_count = 0;
	u32 serial_tweak = 0;
	u32 first_serial = 0;
	u32 serial_increment = 1;
	Packet pkt;
	size_t i;

	buf_init(output);

	ov_log_info("Starting first Ogg to Ogg remux pass");
	ogg_reader_init(&reader, input, input_len, rs->verify_ogg_page_checksums);
	while (ogg_reader_next(&reader, &pkt)) {
		StreamState *ss = stream_find(streams, stream_count, pkt.serial);

		if (pkt.first_in_stream) {
			VorbisOptimizer opt;
			int rc = optimizer_init(&opt, pkt.data, pkt.len, os);

			if (rc == 0) {
				if (reading_vorbis_stream) {
					ov_fail_remux("Remuxing Ogg bitstreams with grouped logical bitstreams is not supported");
				}
				ss = stream_add(&streams, &stream_count, &stream_cap,
				                pkt.serial);
				ss->opt = opt;
				ss->analyzed_count = 1;
				ss->checksum = pkt.checksum_page;
				ss->vorbis_index = (size_t)vorbis_count;
				vorbis_count++;
				page_writer_init(&ss->writer);
				reading_vorbis_stream = 1;
				ov_log_info("Analyzing Ogg Vorbis bitstream with serial %lu",
				            (unsigned long)pkt.serial);
			} else {
				optimizer_free(&opt);
				if (rc != OVE_TOO_SMALL_PACKET &&
				    rc != OVE_UNEXPECTED_PACKET_TYPE &&
				    rc != OVE_INVALID_PACKET_TYPE &&
				    rc != OVE_INVALID_PATTERN) {
					ov_fail_remux("Vorbis optimization error: %s",
					              opt.err.msg);
				}
				ov_log_info("Ignoring non-Vorbis logical bitstream with serial %lu",
				            (unsigned long)pkt.serial);
			}
		} else if (ss) {
			int is_audio = 0;
			u16 bs = 0;
			int rc;

			reading_vorbis_stream = !pkt.last_in_stream;
			rc = optimizer_analyze(&ss->opt, pkt.data, pkt.len,
			                       &is_audio, &bs);
			if (rc != 0) {
				ov_fail_remux("Vorbis optimization error: %s",
				              ss->opt.err.msg);
			}

			if (ss->analyzed_count <= 2 || is_audio) {
				if (!ss->has_first_audio_info && pkt.last_in_page &&
				    is_audio) {
					ss->has_first_audio_info = 1;
					ss->first_audio_gp =
					        i64_from_u64_bits(pkt.absgp_page);
					ss->first_audio_packet_number =
					        ss->analyzed_count;
				}
				ss->analyzed_count++;
				ss->checksum ^= pkt.checksum_page;
			}
		}
		free(pkt.data);
	}
	ogg_reader_free(&reader);
	ov_log_info("First Ogg to Ogg remux pass completed");

	if (stream_count == 0 && rs->error_on_no_vorbis_streams)
		ov_fail_remux("No Vorbis bitstream found. Is this Ogg Vorbis data?");

	if (rs->randomize_stream_serials) {
		for (i = 0; i < stream_count; i++)
			serial_tweak ^= streams[i].checksum;
		random_serials(rs, serial_tweak, &first_serial,
		               &serial_increment);
	} else {
		first_serial = rs->first_stream_serial_offset;
		serial_increment = 1;
	}

	ov_log_info("Starting second Ogg to Ogg remux pass");
	for (i = 0; i < stream_count; i++) {
		streams[i].optimized_count = 0;
		memset(&streams[i].gran, 0, sizeof(GranuleState));
		page_writer_free(&streams[i].writer);
		page_writer_init(&streams[i].writer);
	}

	ogg_reader_init(&reader, input, input_len, rs->verify_ogg_page_checksums);
	{
		u32 last_logged_serial = 0;
		int have_logged = 0;

		while (ogg_reader_next(&reader, &pkt)) {
			StreamState *ss = stream_find(streams, stream_count,
			                              pkt.serial);
			Buf out;
			int keep = 0;
			int has_bs = 0;
			u16 bs = 0;
			int rc;
			int is_last;
			int end_stream;
			int end_page;
			I64 gp;
			u32 out_serial;

			if (!ss) {
				free(pkt.data);
				continue;
			}
			if (!have_logged || last_logged_serial != pkt.serial) {
				ov_log_info("Optimizing Ogg Vorbis bitstream with serial %lu",
				            (unsigned long)pkt.serial);
				last_logged_serial = pkt.serial;
				have_logged = 1;
			}

			buf_init(&out);
			rc = optimizer_rewrite(&ss->opt, pkt.data, pkt.len,
			                       ss->optimized_count, &out, &keep,
			                       &has_bs, &bs);
			if (rc != 0)
				ov_fail_remux("Vorbis optimization error: %s",
				              ss->opt.err.msg);

			if (!keep) {
				buf_free(&out);
				free(pkt.data);
				continue;
			}

			is_last = (ss->optimized_count ==
			           ss->analyzed_count - 1);
			end_stream = is_last;
			end_page = (!is_last && (ss->optimized_count == 0 ||
			                         ss->optimized_count == 2));
			gp = granule_position_for_packet(has_bs, bs,
			                                 ss->optimized_count,
			                                 pkt.absgp_page, is_last,
			                                 rs, ss);
			out_serial = first_serial +
			             serial_increment *
			                     (u32)ss->vorbis_index;
			page_writer_write_packet(&ss->writer, output, out.data,
			                         out.len, out_serial, end_stream,
			                         end_page, gp);
			buf_free(&out);
			free(pkt.data);
			ss->optimized_count++;
		}
		ogg_reader_free(&reader);
	}
	ov_log_info("Second Ogg to Ogg remux pass completed");

	for (i = 0; i < stream_count; i++) {
		optimizer_free(&streams[i].opt);
		page_writer_free(&streams[i].writer);
	}
	free(streams);
}

/* ------------------------------------------------------------------ */
/* Command-line parsing                                               */
/* ------------------------------------------------------------------ */

typedef struct {
	int help;
	int version;
	int quiet;
	int verbose;
	const char *remuxer;
	const char *vendor_string_action;
	const char *comment_fields_action;
	const char **remuxer_options;
	size_t remuxer_option_count;
	const char **free_args;
	size_t free_arg_count;
} Cli;

static void cli_error(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fprintf(stderr,
	        "Run optivorbis -h to see command line argument help\n");
	exit(1);
}

static const char *option_value(int argc, char **argv, int *index,
                                const char *name, const char *inline_value)
{
	if (inline_value)
		return inline_value;
	if (*index + 1 >= argc)
		cli_error("Argument to option '%s' missing", name);
	(*index)++;
	return argv[*index];
}

static void cli_add_free(Cli *cli, const char *arg)
{
	cli->free_args = (const char **)ov_realloc(
	        (void *)cli->free_args,
	        (cli->free_arg_count + 1) * sizeof(char *));
	cli->free_args[cli->free_arg_count++] = arg;
}

static void cli_add_remuxer_option(Cli *cli, const char *arg)
{
	cli->remuxer_options = (const char **)ov_realloc(
	        (void *)cli->remuxer_options,
	        (cli->remuxer_option_count + 1) * sizeof(char *));
	cli->remuxer_options[cli->remuxer_option_count++] = arg;
}

static void cli_parse(Cli *cli, int argc, char **argv)
{
	int i = 1;
	int stop_options = 0;

	memset(cli, 0, sizeof(*cli));

	while (i < argc) {
		const char *arg = argv[i];

		if (stop_options || arg[0] != '-' || arg[1] == '\0') {
			stop_options = 1;
			cli_add_free(cli, arg);
			i++;
			continue;
		}

		if (strcmp(arg, "--") == 0) {
			stop_options = 1;
			i++;
			continue;
		}

		if (arg[1] == '-') {
			const char *name = arg + 2;
			const char *eq = strchr(name, '=');
			char namebuf[64];
			const char *value = NULL;
			size_t name_len;

			if (eq) {
				name_len = (size_t)(eq - name);
				value = eq + 1;
			} else {
				name_len = strlen(name);
			}
			if (name_len >= sizeof(namebuf))
				cli_error("Unrecognized option: '%s'", arg);
			memcpy(namebuf, name, name_len);
			namebuf[name_len] = '\0';

			if (strcmp(namebuf, "help") == 0) {
				cli->help = 1;
			} else if (strcmp(namebuf, "version") == 0) {
				cli->version = 1;
			} else if (strcmp(namebuf, "quiet") == 0) {
				cli->quiet = 1;
			} else if (strcmp(namebuf, "verbose") == 0) {
				cli->verbose++;
			} else if (strcmp(namebuf, "remuxer") == 0) {
				cli->remuxer = option_value(argc, argv, &i,
				                            "remuxer", value);
			} else if (strcmp(namebuf, "vendor_string_action") == 0) {
				cli->vendor_string_action =
				        option_value(argc, argv, &i,
				                     "vendor_string_action", value);
			} else if (strcmp(namebuf, "comment_fields_action") == 0) {
				cli->comment_fields_action =
				        option_value(argc, argv, &i,
				                     "comment_fields_action", value);
			} else if (strcmp(namebuf, "remuxer_option") == 0) {
				cli_add_remuxer_option(
				        cli, option_value(argc, argv, &i,
				                          "remuxer_option", value));
			} else {
				cli_error("Unrecognized option: '%s'", arg);
			}
			i++;
			continue;
		}

		{
			const char *p = arg + 1;
			while (*p) {
				if (*p == 'h') {
					cli->help = 1;
				} else if (*p == 'q') {
					cli->quiet = 1;
				} else if (*p == 'v') {
					cli->verbose++;
				} else if (*p == 'r') {
					const char *value = NULL;
					if (p[1] != '\0') {
						value = p + 1;
					}
					cli->remuxer = option_value(
					        argc, argv, &i, "remuxer", value);
					p = p + strlen(p) - 1;
				} else {
					cli_error("Unrecognized option: '-%c'", *p);
				}
				p++;
			}
			i++;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Help / version output                                              */
/* ------------------------------------------------------------------ */

static void print_header(void)
{
	printf("%s\n", OV_VERSION_TAG);
	printf("Command-line interface application for lossless Vorbis optimization and repair\n");
	printf("Copyright (C) Alejandro González <me@alegon.dev>\n");
}

static void print_help(void)
{
	static const char *const help_lines[] = {
		"",
		"Usage:",
		"    optivorbis [OPTION]... <input file> <output file or ->",
		"",
		"Options:",
		"    -h, --help          Prints information about the accepted command line",
		"                        arguments and exits.",
		"        --version       Prints version and copyright information, then exits.",
		"    -q, --quiet         When enabled, the program will only print error",
		"                        messages, unless -h is specified.",
		"    -v, --verbose       Increases the verbosity of the messages. Can be",
		"                        repeated several times.",
		"    -r, --remuxer REMUXER",
		"                        The remuxer to use for managing the encapsulation of",
		"                        Vorbis streams in a container. If not specified, it",
		"                        will be automatically deduced from the extension of",
		"                        the output file.",
		"                        Available remuxers: ogg2ogg",
		"        --vendor_string_action VENDOR-STRING-ACTION",
		"                        Changes how the vendor string contained in the Vorbis",
		"                        identification header will be dealt with.",
		"                        Available actions: copy, replace, appendTag,",
		"                        appendShortTag, empty",
		"        --comment_fields_action COMMENT-FIELDS-ACTION",
		"                        Changes how the user comment fields contained in the",
		"                        Vorbis comment header will be dealt with.",
		"                        Available actions: copy, delete",
		"        --remuxer_option OPTION=VALUE",
		"                        Sets a remuxer-specific option to a value.",
		"                        -----------------------",
		"                        ogg2ogg remuxer options",
		"                        -----------------------",
		"                        - randomize_stream_serials=BOOLEAN",
		"                        If set to true, the stream serials will be randomized,",
		"                        following the intent of the Ogg specification, and the",
		"                        presence of the SOURCE_DATE_EPOCH environment variable",
		"                        will determine whether a reproducible randomization",
		"                        algorithm will be used. Set to false to disable this",
		"                        behavior and have more control over the serials. The",
		"                        default value is true.",
		"                        - first_stream_serial_offset=INTEGER",
		"                        A zero or positive integer that sets the offset that",
		"                        will be added to the serial of the first stream. When",
		"                        not randomizing stream serials, the offset matches the",
		"                        serial that will be used for the first stream. The",
		"                        default value is 0.",
		"                        - ignore_start_sample_offset=BOOLEAN",
		"                        Sets whether a non-zero calculated granule position",
		"                        for the first audio sample will be honored when",
		"                        recomputing granule positions in the generated Ogg",
		"                        file or not. This usually is a good thing, but for",
		"                        increased compatibility with some players or dedicated",
		"                        purposes it may be advised to ignore this offset. The",
		"                        default value is false.",
		"                        - error_on_no_vorbis_streams=BOOLEAN",
		"                        Sets whether not finding any Vorbis stream within the",
		"                        Ogg container will be considered an error condition.",
		"                        The default value is true, which means that not",
		"                        finding any Vorbis stream will be considered an error.",
		"                        This usually is the most desirable behavior.",
		"                        - verify_ogg_page_checksums=BOOLEAN",
		"                        Sets whether the CRC checksum value embedded in Ogg",
		"                        pages will be verified to match their data. This is",
		"                        usually a good thing to do, as most of the time a CRC",
		"                        mismatch signals an Ogg Vorbis stream that was",
		"                        corrupted in transit or improperly modified and is",
		"                        thus likely to be broken beyond repair. However, for",
		"                        repairing Ogg Vorbis streams that are otherwise mostly",
		"                        okay, fuzzing, or for advanced data recovery use",
		"                        cases, it can be a good idea to let OptiVorbis ignore",
		"                        such errors and recompute such checksums. The default",
		"                        value is true.",
		""
	};
	size_t i;
	print_header();
	for (i = 0; i < sizeof(help_lines) / sizeof(help_lines[0]); i++) {
		fputs(help_lines[i], stdout);
		fputc('\n', stdout);
	}
}

/* ------------------------------------------------------------------ */
/* Option value parsing                                               */
/* ------------------------------------------------------------------ */

static int parse_bool(const char *s, int *out)
{
	if (strcmp(s, "true") == 0) {
		*out = 1;
		return 1;
	}
	if (strcmp(s, "false") == 0) {
		*out = 0;
		return 1;
	}
	return 0;
}

static int parse_u32(const char *s, u32 *out)
{
	unsigned long v = 0;
	int any = 0;

	while (*s >= '0' && *s <= '9') {
		unsigned long digit = (unsigned long)(*s - '0');
		if (v > 429496729UL)
			return 0;
		if (v == 429496729UL && digit > 5)
			return 0;
		v = v * 10 + digit;
		any = 1;
		s++;
	}
	if (!any || *s != '\0')
		return 0;
	*out = (u32)v;
	return 1;
}

static int find_remuxer_option(const Cli *cli, const char *name,
                               const char **value_out)
{
	size_t i;

	for (i = 0; i < cli->remuxer_option_count; i++) {
		const char *opt = cli->remuxer_options[i];
		const char *eq = strchr(opt, '=');
		if (!eq)
			continue;
		if ((size_t)(eq - opt) == strlen(name) &&
		    memcmp(opt, name, (size_t)(eq - opt)) == 0) {
			*value_out = eq + 1;
			return 1;
		}
	}
	return 0;
}

static void apply_remuxer_options(const Cli *cli, RemuxSettings *rs)
{
	const char *value;

	if (find_remuxer_option(cli, "randomize_stream_serials", &value)) {
		if (!parse_bool(value, &rs->randomize_stream_serials))
			cli_error("Invalid value for randomize_stream_serials remuxer option: invalid digit found in string");
	}
	if (find_remuxer_option(cli, "first_stream_serial_offset", &value)) {
		if (!parse_u32(value, &rs->first_stream_serial_offset))
			cli_error("Invalid value for first_stream_serial_offset remuxer option: invalid digit found in string");
	}
	if (find_remuxer_option(cli, "ignore_start_sample_offset", &value)) {
		if (!parse_bool(value, &rs->ignore_start_sample_offset))
			cli_error("Invalid value for ignore_start_sample_offset remuxer option: invalid digit found in string");
	}
	if (find_remuxer_option(cli, "error_on_no_vorbis_streams", &value)) {
		if (!parse_bool(value, &rs->error_on_no_vorbis_streams))
			cli_error("Invalid value for error_on_no_vorbis_streams remuxer option: invalid digit found in string");
	}
	if (find_remuxer_option(cli, "verify_ogg_page_checksums", &value)) {
		if (!parse_bool(value, &rs->verify_ogg_page_checksums))
			cli_error("Invalid value for verify_ogg_page_checksums remuxer option: invalid digit found in string");
	}
}

/* ------------------------------------------------------------------ */
/* File helpers                                                       */
/* ------------------------------------------------------------------ */

static u8 *read_whole_file(FILE *f, size_t *len_out)
{
	Buf b;
	u8 chunk[65536];
	size_t n;

	buf_init(&b);
	for (;;) {
		n = fread(chunk, 1, sizeof(chunk), f);
		if (n > 0)
			buf_append(&b, chunk, n);
		if (n < sizeof(chunk)) {
			if (ferror(f)) {
				buf_free(&b);
				return NULL;
			}
			break;
		}
	}
	if (!b.data)
		b.data = (u8 *)ov_malloc(1);
	*len_out = b.len;
	return b.data;
}

static int path_extension_is_ogg(const char *path)
{
	const char *base = path;
	const char *p;
	const char *dot = NULL;

	for (p = path; *p; p++) {
		if (*p == '/' || *p == '\\')
			base = p + 1;
	}
	for (p = base; *p; p++) {
		if (*p == '.')
			dot = p;
	}
	if (!dot || dot == base)
		return 0;
	dot++;
	return strcmp(dot, "ogg") == 0 || strcmp(dot, "oga") == 0 ||
	       strcmp(dot, "ogx") == 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	Cli cli;
	RemuxSettings rs;
	OptimizerSettings os;
	const char *input_name;
	const char *output_name;
	const char *remuxer;
	FILE *input_file;
	FILE *output_file;
	u8 *input_data;
	size_t input_len = 0;
	Buf output;
	clock_t begin;
	double elapsed;

#ifdef _WIN32
	_setmode(_fileno(stdout), _O_BINARY);
#endif

	cli_parse(&cli, argc, argv);

	if (cli.help) {
		print_help();
		return 0;
	}
	if (cli.version) {
		print_header();
		return 0;
	}

	ov_verbosity = cli.quiet ? 0 : 2 + cli.verbose;
	if (!cli.quiet) {
		print_header();
		printf("\n");
	}

	if (cli.free_arg_count != 2)
		cli_error("Too many or few file arguments specified");

	input_name = cli.free_args[0];
	output_name = cli.free_args[1];

	remux_settings_default(&rs);
	optimizer_settings_default(&os);
	apply_remuxer_options(&cli, &rs);

	if (cli.vendor_string_action) {
		const char *v = cli.vendor_string_action;
		if (strcmp(v, "copy") == 0)
			os.vendor_string_action = OV_VENDOR_COPY;
		else if (strcmp(v, "replace") == 0)
			os.vendor_string_action = OV_VENDOR_REPLACE;
		else if (strcmp(v, "appendTag") == 0)
			os.vendor_string_action = OV_VENDOR_APPEND_TAG;
		else if (strcmp(v, "appendShortTag") == 0)
			os.vendor_string_action = OV_VENDOR_APPEND_SHORT_TAG;
		else if (strcmp(v, "empty") == 0)
			os.vendor_string_action = OV_VENDOR_EMPTY;
		else
			cli_error("Invalid value for vendor_string_action option: %s",
			          v);
	}
	if (cli.comment_fields_action) {
		const char *v = cli.comment_fields_action;
		if (strcmp(v, "copy") == 0)
			os.comment_fields_action = OV_COMMENTS_COPY;
		else if (strcmp(v, "delete") == 0)
			os.comment_fields_action = OV_COMMENTS_DELETE;
		else
			cli_error("Invalid value for comment_fields_action option: %s",
			          v);
	}

	if (cli.remuxer) {
		if (strcmp(cli.remuxer, "ogg2ogg") != 0)
			cli_error("The specified remuxer is not valid: %s",
			          cli.remuxer);
		remuxer = cli.remuxer;
	} else if (strcmp(output_name, "-") != 0 &&
	           path_extension_is_ogg(output_name)) {
		remuxer = "ogg2ogg";
	} else {
		cli_error("No remuxer was specified, and no remuxer could be guessed from the file extension");
		return 1;
	}
	(void)remuxer;

	input_file = fopen(input_name, "rb");
	if (!input_file)
		cli_error("Could not open input file: %s", strerror(errno));

	output_file = strcmp(output_name, "-") == 0 ? stdout
	                                            : fopen(output_name, "wb");
	if (!output_file)
		cli_error("Could not open output file: %s", strerror(errno));

	input_data = read_whole_file(input_file, &input_len);
	if (!input_data)
		cli_error("Could not read input file");
	fclose(input_file);

	ov_log_info("Processing %s and saving to %s with Ogg Vorbis remuxer...",
	            input_name, output_name);

	begin = clock();
	remux(input_data, input_len, &rs, &os, &output);
	elapsed = (double)(clock() - begin) / (double)CLOCKS_PER_SEC;
	ov_log_info("Optimization and repairs completed in %.3f s. Have a nice day!",
	            elapsed);

	if (output.len > 0 &&
	    fwrite(output.data, 1, output.len, output_file) != output.len)
		cli_error("Could not write output file");
	if (output_file != stdout)
		fclose(output_file);
	else
		fflush(stdout);

	buf_free(&output);
	free(input_data);
	return 0;
}
