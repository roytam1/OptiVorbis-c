# OptiVorbis-c89

A functional equivalent clone of [OptiVorbis](https://github.com/OptiVorbis/OptiVorbis)
written in C89 (ISO C90), with no dependencies beyond the C standard library.

It performs lossless, format-preserving, two-pass optimization and repair of
complete, seekable Ogg Vorbis (`.ogg`) streams, reducing their size without
changing the decoded audio samples. It is a port of OptiVorbis v0.3.2.

## What it does

The optimizer implements the same optimizations as OptiVorbis:

- Computes mathematically optimal Huffman codewords for every Vorbis codebook
  from the measured symbol frequencies of the actual audio packets.
- Removes trailing runs of unused codebook entries, respecting residue
  classbook and vector-lookup constraints.
- Packs Vorbis packets into as few Ogg pages as possible.
- Removes padding at the end of Vorbis packets.
- Drops zero-sized / undecodable audio packets that decoders must ignore.
- Recomputes Ogg page granule positions, supporting non-zero initial sample
  offsets (live recordings, sample truncation) and repairing corrupt granule
  data.
- Ignores non-Vorbis logical bitstreams (such as Ogg Skeleton) and strips them.
- Optionally rewrites or clears the vendor string and user comments.
- Recomputes Ogg page CRCs, and can optionally ignore CRC mismatches to repair
  otherwise readable files.

The port includes a from-scratch implementation of:

- the Vorbis I bitpacking convention (section 2),
- Vorbis Huffman codebook construction and optimal code length computation
  (Moffat's in-place algorithm),
- setup header parsing and rewriting (codebooks, floors, residues, mappings,
  modes),
- Vorbis audio packet parsing sufficient to find all codewords,
- Ogg page reading/writing, CRC-32, packet continuation and granule handling.

## Building

Requirements: a C89 compiler and `make`. With GCC:

```sh
make
```

The result is `optivorbis` (`optivorbis.exe` on Windows). The build has been
tested with GCC 16 in `-std=c89 -pedantic` mode.

### Microsoft Visual C++ 6.0

A NMake makefile is provided. From a command prompt:

```bat
call "C:\Program Files (x86)\Microsoft Visual Studio\VC98\Bin\VCVARS32.BAT"
nmake /f Makefile.msvc
```

This produces `optivorbis.exe`. The sources use only C89 features and also
compile cleanly with VC6 at warning level `/W3`. The VC6-built executable was
verified to produce byte-identical output files to the GCC-built executable on
the test corpus.

## Usage

```
optivorbis [OPTION]... <input file> <output file or ->
```

Options are the same as the Rust CLI:

- `-h, --help`
- `--version`
- `-q, --quiet`
- `-v, --verbose` (repeatable)
- `-r, --remuxer REMUXER` (only `ogg2ogg`)
- `--vendor_string_action copy|replace|appendTag|appendShortTag|empty`
- `--comment_fields_action copy|delete`
- `--remuxer_option OPTION=VALUE`

`ogg2ogg` remuxer options:

- `randomize_stream_serials=BOOLEAN` (default `true`)
- `first_stream_serial_offset=INTEGER` (default `0`)
- `ignore_start_sample_offset=BOOLEAN` (default `false`)
- `error_on_no_vorbis_streams=BOOLEAN` (default `true`)
- `verify_ogg_page_checksums=BOOLEAN` (default `true`)

Examples:

```sh
optivorbis input.ogg output.ogg
optivorbis --comment_fields_action delete --vendor_string_action empty in.ogg out.ogg
optivorbis -q --remuxer_option randomize_stream_serials=false in.ogg out.ogg
optivorbis -q -r ogg2ogg in.ogg - > out.ogg
```

If the output is `-`, the optimized stream is written to standard output.
Use `-q` in that case so the informational banner does not precede the binary
data, exactly as with the original CLI.

`SOURCE_DATE_EPOCH` is honored for reproducible stream serial randomization,
as in the original tool.

## Verification

The port was compared against the reference Rust implementation (v0.3.2,
current master) using the project's test resources and additional generated
inputs:

- All outputs decode to bit-identical PCM audio compared with both the input
  and the Rust output (checked with libsndfile and FFmpeg).
- Ogg page serials, sequence numbers, flags and granule positions match the
  Rust output exactly for plain, chained, Skeleton-containing, 6-channel,
  zero-packet, and non-zero-start-offset streams.
- Comment and identification headers are byte-for-byte identical to the Rust
  output.
- Most setup headers and audio packets are byte-identical too. The only
  observed differences are swaps of two codeword lengths between entries that
  have exactly the same observed frequency. Both assignments are optimal and
  encode the audio identically; the choice between them is implementation
  defined (the Rust implementation uses an unstable sort with an arbitrary tie
  order). As a result, output files may differ from the Rust tool by a few
  bytes while remaining functionally equivalent.

## Limitations

- `unsigned int` is assumed to be 32 bits and `unsigned char` 8 bits, as is
  the case on all mainstream platforms. This is checked at compile time.
- The input is read into memory and processed in two passes over that buffer,
  rather than seeking over a stream. This keeps the implementation simple and
  avoids 64-bit file-offset portability problems in C89.
- Only Vorbis I floor type 1 is supported, matching OptiVorbis.
- Vorbis streams with grouped (concurrently multiplexed) logical streams are
  rejected.
- As with OptiVorbis, the two-pass design is not suitable for live streaming.

## License

This port is licensed under the same terms as OptiVorbis: either the GNU Affero
General Public License, version 3 or later (`LICENSE`), or the BSD 3-Clause
"New" or "Revised" License (`LICENSE.BSD-3-Clause`), at your option.
