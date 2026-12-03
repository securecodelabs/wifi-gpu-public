# Usage

Run `wifi-gpu --help` and `wifi-gpu recover --mode mask --help` for the complete CLI.
Input is HC22000 (supported record types 01–04). `inspect --hashes FILE` validates
and describes records without searching. Password candidates are byte strings
of 8–63 bytes; UTF-16 wordlists are rejected. Use `--wordlist-format hex` for hexadecimal
byte encodings, and UTF-8 or byte-oriented text for ordinary wordlists.

## Read hashes from a pipe

Use `--hashes -` with `inspect` or `recover` to read HC22000 from stdin:

```sh
wifi-cap2hashcat capture.pcapng |
  wifi-gpu recover --mode wordlist --hashes - --backend opencl --wordlist words.txt --results-file results.json
```

The same syntax works in PowerShell. Bash scripts should enable `set -o pipefail`
to report upstream conversion failures. Keep converter stderr separate from the
pipe. For CPU recovery, replace `--backend opencl` with `--backend cpu`.

The stream is validated through EOF before recovery, with the same parser limits
as a hash file. Empty or malformed input fails. Wordlists remain files. Sessions
can resume by piping the exact same bytes again; changed bytes or line endings
change the session identity. A file literally named `-` can be read as `./-`.

Stdin support requires WiFi GPU 0.17.0 or newer. See the [pipeline guide](pipeline.md)
for Windows, Linux, synthetic captures and complete checkpoint/resume examples.

## Wordlists, masks, and hybrids

`--wordlist`, `--mask`, and `--mask-file` can be repeated. With wordlists and masks
together, `--mode append` appends generated mask bytes; `--mode prepend` reverses that. Choose `--mode wordlist` or `--mode mask` for a single source type. Modes are required.
Repeated wordlist entries are repeated attempts.

| Token | Characters |
| --- | --- |
| `?l`, `?u` | Lowercase / uppercase ASCII letters |
| `?d` | Digits 0–9 |
| `?h`, `?H` | Lowercase / uppercase hexadecimal |
| `?s` | ASCII punctuation and space |
| `?a` | Printable ASCII including space |
| `?b` | All 256 byte values |
| `?1` … `?4` | Custom sets defined by `--charset1` … `--charset4` |
| `??` | Literal question mark |

```sh
wifi-gpu recover --mode mask --backend cpu --hashes tests/fixtures/all-types.hc22000 --mask 'labpass?d?d'
wifi-gpu recover --mode append --backend opencl --hashes network.hc22000 --wordlist words.txt --mask '?d?d'
wifi-gpu recover --mode mask --backend hip --hashes network.hc22000 --charset1 '?u?d' --mask '?1?1?1?1?1?1?1?1'
```

Masks enumerate rightmost position fastest. Mask files contain one mask per line;
blank lines and lines beginning with `#` are ignored. `masks/hex-uppercase-10.txt`
contains `?H?H?H?H?H?H?H?H?H?H`. Keyspaces must fit the supported 64-bit index.

## Compact mask repetition

Use `?H{10}` for exactly ten uppercase hexadecimal characters, or `?d{0,4}`
for zero through four digits. Bounds are inclusive and required; leading zeros
are included. For example:

```sh
wifi-gpu preview --mode append --wordlist words.txt --mask '?d{0,4}' --backend cpu
wifi-gpu recover --mode prepend --wordlist words.txt --mask '?d{0,4}' --hashes network.hc22000 --backend hip
```

This gives 11,111 raw positions per word, including the word alone. The combined
password still must contain 8–63 bytes. Repetition works on built-in charset
tokens and `?1`–`?4`, anywhere in direct masks or mask-file lines. Use `{n}` or
`{min,max}` with bounds in 0–63. Unbounded forms, groups and alternatives are
unsupported. Do not combine repetition with `--increment`.

Each mask expands in place, shortest total byte length first. Equal-length
shapes use left-to-right repetition-count order; positions within each shape
change rightmost first. Duplicate candidates retain their positions. Budgets,
offsets and resume cover the full sequence. Maximum expanded length is 63 bytes,
with at most 10,000 expanded masks and a combined 64-bit keyspace.

Repetition applies only to charset tokens: `a{3}` and `??{3}` stay literal.
Use `?{` and `?}` for literal braces, including immediately after a charset:
`?d?{2?}` means one digit followed by literal `{2}`. Custom charset definitions
do not interpret repetition. This compact syntax is a wifi-gpu extension; Hashcat
does not accept it. Use explicit masks or Hashcat's increment options there.

## Incremental mask lengths

`--increment` searches ascending prefixes of each mask, using
`--increment-min N` and `--increment-max N` to select the range:

```sh
wifi-gpu recover --mode mask --backend hip --hashes network.hc22000 --mask 'Home?d?d?d?d?d?d' --increment --increment-min 8 --increment-max 10 --checkpoint-file recovery.session
```

This searches `Home` followed by four, five, then six digits: 10,000 + 100,000 +
1,000,000 = 1,110,000 candidates. The default minimum is 8 bytes for standalone
masks and 1 mask byte for hybrids. The default maximum is the supplied mask's
length; an explicit maximum is capped at that length. Bounds require
`--increment`, must be ordered within 8–63 (0–63 for hybrids), and the mask
must reach the minimum. Incrementing never extends the supplied mask.

Lengths count generated bytes, including literal bytes, rather than mask text
characters. UTF-8 literals can therefore be split at a byte boundary. Hybrid
bounds apply only to the mask part; combined word/mask candidates still must
contain 8–63 bytes. Each repeated mask or mask-file entry expands in place,
shortest prefix first; the rightmost position changes fastest within a prefix.
Custom character sets and `??` work in incremental masks too.

One runtime/candidate budget covers the entire range. Progress and checkpoints
use the combined candidate order, so resume continues across length boundaries.
Repeat the same incremental options when resuming. The combined keyspace must
fit a 64-bit index, and at most 10,000 expanded masks are supported. This feature
uses v2 only; legacy option names and checkpoint formats are rejected.

## Results, progress, and resume

Use `--results-file results.json --checkpoint-file recovery.session` to retain results and a
checkpoint. Ctrl+C requests a checkpoint and interruption; Linux SIGTERM also
requests a graceful stop. Resume by repeating the original input options:

```sh
wifi-gpu recover --mode wordlist --backend opencl --hashes network.hc22000 --wordlist words.txt --results-file results.json --resume-from recovery.session
```

Input contents, candidate order, masks, character sets, kernel content and nonce policy must match. Paths may change when content is identical. Backend,
device, and batch size can change. `--candidate-offset` cannot be combined with `--resume-from`.
A partial batch is replayed after interruption so candidates are not lost.
Snapshots are atomic; their checksums detect corruption, not malicious edits.
Result/session files contain recovered secrets and should be kept private.

`--candidate-limit N` bounds candidate enumeration; `--time-limit SECONDS` bounds recovery time
between work boundaries. Zero means unlimited. `--progress-interval SECONDS` controls
progress reports. `--progress-json` writes bounded schema-2 NDJSON progress/complete/error events to stdout,
with diagnostic stderr separate, including source-loading progress and the latest batch candidate in hex; protect
these logs too. Totals count valid candidates and may be null when unavailable.

CPU mode accepts `--cpu-threads 1..64`. GPU mode accepts `--device-index`, `--batch-size`,
`--workgroup-size 1..256`, and `--pbkdf2-chunk-size` (OpenCL/Vulkan 1..1024; HIP 1..256). HIP
defaults to batch 262144 for one exact-nonce WPA2 record with the bundled kernel,
and 4096 for other inputs. Other backends default to 1024. Explicit batch sizes
are preserved. Preview with `--hashes` resolves the same input-dependent default
as recovery; without hashes it cannot inspect the verification workload. CPU batches stop at
4096; every GPU backend supports up to 262144. Vulkan chunks above 256 opt
into a longer adaptive submission target; see [Vulkan setup](vulkan.md).
OpenCL retains its adaptive 50 ms launch target; see [OpenCL setup](opencl.md).

| Recovery exit code | Meaning |
| --- | --- |
| 0 | All records recovered |
| 1 | Error |
| 2 | Candidate sources exhausted |
| 3 | Interrupted |
| 4 | Search limit reached |

Treat exit codes 2–4 as job outcomes, not successful password recovery.

## Preview and explicit zero-length hybrids

```sh
wifi-gpu preview --mode append --wordlist words.txt --mask '?d?d?d?d' --increment --increment-min 0 --increment-max 4 --backend cpu
wifi-gpu capabilities --json
```

This includes each original word plus every 1–4 digit suffix: 11,111 raw positions per word. Short base words remain usable when the completed password reaches 8 bytes. `--mode prepend` puts digits first. Case changes/transliteration must already exist in the wordlist; nothing is inferred.

Preview returns schema 2 with raw/valid counts, bounded ordered samples, resolved mask ranges and effective execution settings. `--preview-count` selects 0–100 samples; `--hashes` optionally includes validated input inspection. Ordered `--mask` and `--mask-file` occurrences remain interleaved. Files contain plain masks, not full Hashcat .hcmask records/rules.

V2 u64 sizes/cursors/counts/timestamps are decimal strings; bounded record counts and execution knobs remain numbers. Offsets and candidate limits count raw positions, including invalid-length candidates; actual tested work is separate. Checkpoints store initial offset, next cursor and tested work independently. Time limits accept seconds or s/m/h beyond 24 hours (up to 100 years), covering the search phase at work boundaries.

Wordlist lines preserve input bytes, strip LF and one CR, strip UTF-8 BOM only on the first text line, reject UTF-16 BOMs, and require well-formed hex on every hex line. Empty or final out-of-range candidates are skipped; lines larger than 1 MiB are rejected. Preview/initialization/resume use streaming verified scans, so large lists can take time to open. Progress reports source loading and restoring position, both cancellable.
