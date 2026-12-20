# Proposal: thin archives that keep their signature

Status: **implemented** in format 0.7.0 (zar 0.9.0), as specified in FORMAT.md §5.7, with these
differences:

- **Thinning that drops nothing** (§6.1) writes an ordinary signed archive, as merging back to a
  full one does, not a copy of the source byte for byte: a second copy of the index is left out.
- **The range source** (§6.2) is not inside `ArchiveReader`. `thin_from_ranges()` takes a function
  that reads a range, stages the head and then the planned ranges in a sparse temporary file, and
  reads the archive from there. So a range is checked against its hashes after it has all arrived,
  as the thin archive is written, and not block by block on arrival.
- **`--plan` needs a full archive with a head index,** and refuses a thin copy.
- **`AbsentError`** comes from the library, when a block that was left out is asked for. `unzar`
  warns about an absent path without it.
- **`rezar --slices`** works too, marking directories when an archive is rewritten.

The rest is the design as it was agreed on 2026-12-19, after review against FORMAT.md and the code.
Section 0 is the brief given to the implementer. Section 10 says what the review changed, and why.

## 0. To the implementer

You are working in the zar repository (`~/devel/zar`): the format (`FORMAT.md`), the C++ library
(`src/zar/`), the tools `zar`, `unzar`, `rezar` (`src/*_main.cpp`, `man/*.1.in`) and the tests
(`tests/`). Read `FORMAT.md` in full first, especially §2 (alignment, base and offsets), §4
(blocks), §5.4 (head index), §5.6 (signatures), §6.5 (fields), §6.6 (sub-indexes), §6.7 (hashes)
and §8 (versioning), then `PROPOSAL-signing.md`, which this extends and whose style this follows.

**The task**, in order. Each phase ends with its tests passing, and each new test must be seen to
fail at least once (break the code it checks, watch it fail, restore it): a green test that has
never been red proves nothing.

1. **The format** (§3): write `FORMAT.md` §5.7 "Thin archives", the THIN block type in §4.2, the
   DROPPABLE field in §6.5, and the version history entry in §8. Amend what is no longer quite
   true: §5.2 (the root may be a THIN block), §5.4 (the order of a thin archive's data blocks) and
   §5.6 ("a signature covers the whole archive" gains "except what it marks as droppable"). The
   format version becomes **0.7.0**. Review the text against §4 before writing any code.
2. **Encoding and decoding:** the THIN block (beside `signature.*`, using `fields.hpp`) and the
   DROPPABLE field (`index.*`). Format tests: round trip, and every rule in §3.2 that makes a THIN
   block invalid.
3. **The reader** (`archive_reader.*`): the root chain through THIN, logical-to-physical offset
   translation, the open-time check (§3.4), listing that leaves out what is absent, an API that
   says what is absent, the two new errors, and `unzar`'s note and `--require-full` (§3.5). Reader
   tests built from small hand-made archives.
4. **The writer's slice layout** (§5): `zar --slices=GLOB`, with dedup across slices. Writer tests
   proving that the blocks only one slice uses are one byte range.
5. **Thinning, locally** (§6.1): `rezar --thin=...`, thin-of-thin, `rezar --merge-thin`. Signing
   tests: a thin copy verifies with the publisher's key, and every tampering in §4 fails.
6. **Reproducible output** (§5.3): `--mtime=SECONDS`, as TODO.md's "App bundles" item 2 asks. Two
   runs over the same input give the same bytes.
7. **Thinning from a range source** (§6.2): the reader reading through a byte-range source, and
   `--plan`. Tests with a counting range source that prove only the planned ranges are read.
8. **Docs:** man pages, README (features), TODO.md (remove what is done, add what is left), and
   this file's status line, listing any differences from the design as PROPOSAL-signing.md does.
   A fuzz target for THIN parsing in `fuzz/`.

**Rules.** Follow the code's existing style and structure; C++20 as the rest. Bump the tool
version (`CMakeLists.txt` `project(zar VERSION ...)`, now 0.8.2) when the format changes; 0.9.0
fits. Commit each phase once its tests pass, with a message saying what and why. Don't push
unless asked. Hira-V (the operating system that motivated this) has its own readers of zar (its
kernel, `libunzar`, `zar.lib`) in another repository: **don't edit them**; section 7 lists what
they will need, for the Hira-V side to do later.

**Ask before deciding** anything this proposal turns out to leave open, or if something here
turns out to contradict FORMAT.md, or to be impossible as written.

## 1. Why

Hira-V distributes **multi-architecture bundles**: an app, a library or a driver is one zar
holding a **slice** for each build it has, a folder named `arch_<tag>` (`arch_RV32`,
`arch_RV32_x-a25`, `arch_RV64`, `arch_RV64_x-ttbh`, ...). Slices also appear deeper: a bundle may
carry libraries as `lib/NAME.lib/arch_<tag>/`. Everything outside the slices (`info.cfg`,
`strings/`, `config/`, icons) is common to all machines. A machine's loader uses the first slice
it prefers that exists, so a bundle with fewer slices still works on any machine whose slice it
kept.

So a bundle can be **thinned**: reduced to the slices one machine needs, to save space on a small
card, or downloaded thin in the first place by fetching only the needed byte ranges over HTTP and
assembling a thin zar locally.

The problem is the signature. A signed archive's signature covers its root index's hash, and the
index records **where** each block is (`CHUNKS`, `DICT`, `SUBINDEX` offsets). Thinning moves the
blocks, so rewriting the index to match changes its hash and breaks the publisher's signature.
Re-signing on the device loses the publisher's authority and needs keys everywhere.

This proposal lets a thin archive **keep the publisher's signature block and root index byte for
byte**, and lets the publisher state, in the signed index, what may be thinned away.

## 2. Goals

- **Thinning needs the publisher's permission.** Only directories the publisher marked, in the
  signed index, may be dropped, and only whole. An archive with no marks, which includes every
  archive signed before this feature, can't be thinned: its signature promises what it always did.
- **A thin copy verifies against the publisher's key,** offline, forever, with no re-signing.
- **Thinning never decompresses or recompresses** (as rezar's block copying today).
- **Missing is a normal state, not damage:** a reader of a thin archive sees only what is present,
  says "not in this thin copy" when asked for something that was thinned away, and can say what
  that was.
- **Thin over HTTP with plain range requests:** one or two requests for the head, a few for the
  slices. No server support beyond `Range`.
- **Thin copies of one release can be combined** (adding a slice later) and **thinned again.**

Not a goal: thinning archives that aren't signed, hashed or not. With no signature to keep,
`rezar --delete` already does it, and gives an ordinary archive.

## 3. The format

### 3.1 DROPPABLE: the publisher's permission

A new index field (§6.5):

| Tag | Name | Value | Applies to |
|---:|---|---|---|
| `0x0D` | DROPPABLE | u8: 1 | DIR |

It means: **a thin copy may leave out this directory, with everything under it, as a whole.**
(`0x0C` is left for TODO.md's planned CONTENT_HASH.)

- **Anything not at or under a DROPPABLE directory must be in every thin copy.** So must
  everything under a DROPPABLE directory that isn't dropped: part of one can't go, unless that part
  is itself a DROPPABLE directory.
- **It fails closed.** No field, a value other than 1, or the field on an entry that isn't a DIR
  gives no permission.
- **It is signed,** being in the index, so a thinner can't add it.
- **It means nothing in a full archive,** which reads exactly as it does today. Older readers skip
  the field, as they do any they don't know.
- It isn't a file attribute: `zar` sets it, `unzar` never extracts it, `rezar` keeps it.

A field and not an entry flag, because readers reject an entry with any reserved flag bit set
(§6.3, `decode_entry` in `index.cpp`): a flag would make full archives unreadable to them.

### 3.2 The THIN block, and two offset spaces

A thin archive has two offset spaces:

- **Logical offsets:** the ones the signed structures hold (the SIGNATURE's `ROOT`, every
  `CHUNKS`, `DICT` and `SUBINDEX` offset). They are offsets in the **source** archive, relative to
  its base, exactly as the source wrote them, and are never rewritten.
- **Physical offsets:** where blocks are in the thin archive, relative to its own base (§2.2).

A new block type, **THIN** (`0x0009`), maps one to the other and says what was dropped. In a thin
archive the zar header's `index_offset` and the trailer both point at the THIN block, as they would
at a SIGNATURE block. Its payload is encoded as the SIGNATURE block's is (§5.6: a version byte,
then tag-length-value fields):

```
u8 version = 1
field*
```

| Tag | Name | Value | |
|---:|---|---|---|
| `0x01` | ROOT | i64: the **physical** offset of the SIGNATURE block this thin archive keeps | required |
| `0x02` | MAP | n × (i64 logical_start, i64 physical_start, u64 length): the ranges kept | required |
| `0x03` | DROPPED | one or more × (varint length, path): the directories dropped | required |

Each tag may appear at most once; unknown tags are skipped. A reader rejects a THIN block that
breaks any of these rules:

- **ROOT is a SIGNATURE block.** The root chain of a thin archive is THIN → SIGNATURE → root index.
  A thin archive can't be solid (§5.5), and THIN can't be nested.
- **MAP**'s length is a multiple of 24. Its ranges are sorted by `logical_start`, do not overlap
  logically or physically, and have `length > 0`. Neither end of a range may overflow an i64, and
  its physical bytes lie within the archive, after the zar header. Offsets before the base are
  negative, so ranges may start below zero in either space.
- **DROPPED**'s paths are sorted bytewise, without repeats, and none lies under another. They are
  the bytes of the `PATH` the entry has from the archive's root.

**Translation.** A logical offset `L` is **mapped** if some range has `logical_start <= L <
logical_start + length`; it is then at physical `physical_start + (L - logical_start)`. A block's
header and payload must lie in one range; a block that starts in a range and runs past its end is
damage. `-1` in `CHUNKS` is still a hole, and is never looked up.

**THIN is not signed.** Section 4 explains why that is safe.

**Writing a thin archive:**

- **Block headers carry physical offsets.** The thinning writer copies each block with its header's
  `offset` rewritten to its physical offset and `header_crc` recomputed. Block headers are not
  hashed (§6.7), so this touches nothing signed, and the reader's existing check that a header's
  `offset` matches where it was read from still holds.
- **Alignment is kept.** The thin archive's `align_log2` is the source's, and in every range
  `physical_start` and `logical_start` differ by a multiple of `A`. Bases are multiples of `A`, so
  every payload stays aligned and can still be loaded in place.
- **Layout.** THIN, the SIGNATURE, the root index, and any sub-indexes and dictionaries go **before
  the base** (so `base_offset` is not 0), and the data blocks after it, in increasing logical order.
  A thin archive can then be read from a stream (§5.4), whatever its source was. All the sizes are
  known before anything is written, so this needs no staging.
- **One copy.** A source with a head index has two SIGNATURE blocks, naming two copies of the root
  index. The thin archive keeps the one the source's header names, and the index that names.
- It ends with a trailer, at a multiple of `A`, as any archive should (§2.1, §5.1).

### 3.3 What is present

**What was dropped is stated, never worked out from which blocks are there.** Blocks don't say:
deduplication lets a dropped slice share a block with a kept one, and symbolic links, empty files,
empty directories and files that are all holes have no blocks at all.

- An entry is **absent** if its path is in DROPPED, or under a path that is. Which index lists it
  doesn't matter.
- Every other entry is **present**, and everything it refers to must be there.

Sub-indexes of absent directories may be missing and are not read. Because absence goes by path,
leaving one out can't bring back an entry that it replaced (§6.6, the later entry wins): that
entry's path is under the dropped directory too.

A HARDLINK holds its own `CHUNKS`, so one that is present stays readable even if the entry its
`LINK_TARGET` names is absent.

### 3.4 The open-time check

A reader opening a thin archive checks, before using anything in it:

1. THIN's own rules (§3.2), then the SIGNATURE, and the root index against ROOT_HASH, as in §5.6.
2. Each sub-index not under a dropped path, against its hash, walking down from the root.
3. **Permission:** every path in DROPPED is that of a DIR entry with DROPPABLE. If several entries
   have the path, the one that wins (§6.6) decides.
4. **Completeness:** for every present entry, its `SUBINDEX`, its `DICT` and each of its non-hole
   `CHUNKS` are mapped.

A failure in 3 or 4 rejects the whole archive. The checks read only index blocks, which a reader
reads anyway, and compare offsets with MAP.

They show that everything present is *mapped*, not that it is intact: that is known only as each
block is read and its hash checked, as in a full archive. And they mean something only if the
signature is then verified with a key the caller trusts, since anyone can sign an index that
permits anything.

### 3.5 What readers do with absence

- **Listing** (`readdir`, `unzar -l`) shows only present entries.
- **Opening or extracting** an absent path fails as **absent** ("not in this thin copy"), distinct
  from not-found and from damage. For `unzar`, that is a warning and exit status 1, as a path that
  isn't found is now.
- **The library says what is absent:** whether an archive is thin, the dropped paths, and the
  entries under them where the index lists them.
- **`unzar` always says that an archive is thin,** on standard error, with or without `--verify`:
  a successful `--verify` used to mean that nothing was missing. `unzar -lv` lists what was dropped.
- **`unzar --require-full` refuses a thin archive,** with exit status 2 and before listing or writing
  anything, for scripts that need `--verify` to mean that nothing is missing. It works in every
  mode, and accepts any archive that isn't thin, signed or not.

**Errors.** Two new types in `error.hpp`: `AbsentError`, and `ThinRuleError` ("thinned against its
signature's rules") for a failure of check 3 or 4. Neither derives from `FormatError`:
`ArchiveReader::from_file` takes a FormatError as a damaged index and tries the trailer's copy, and
these are not damage. A malformed THIN block is an ordinary FormatError.

## 4. Security

**What a thin archive promises,** once its signature is verified: everything the publisher didn't
mark as droppable is there, each marked directory is either wholly there or declared dropped, and
nothing read from it can be other than what the publisher signed. As in a full archive, a damaged
or altered block is found when it is read (or by `unzar --scan` or `-t`), not when the archive is
opened.

- **THIN is unsigned, and that is safe.** Every block reached through MAP is checked against its
  hash from the signed index before use, so a hostile MAP can only make blocks fail. DROPPED can
  only claim what the signed DROPPABLE marks permit. Failing is denial, which deleting the file
  achieves too.
- **No mixing releases.** Blocks from another archive can't be slipped in through MAP: they won't
  match this index's hashes. (An identical block from another release is identical content, so it
  changes nothing.)
- **Absence that would change behaviour is never allowed by accident.** A missing file sometimes
  changes what software does instead of making it fail (a missing configuration falls back to
  defaults; a missing deny list allows everything). Nothing can go missing unless the publisher
  marked it, and archives signed before this existed have no marks.
- **No partial slices.** A slice that the loader would choose but could not run (a library without
  its symbols, a program without its data) can't pass the open-time check.
- **What remains: choosing among slices.** Whoever supplies a thin copy chooses which marked
  directories it has, so they can drop a machine's preferred slice and make its loader fall back to
  another the publisher signed. A publisher must mark only directories whose absence is
  acceptable. A loader that cares can see that a slice it prefers was dropped (§3.5), and say so or
  refuse.
- **Rollback** is as before (§5.6, "what the format leaves to the application"): a thin copy
  carries the source's SEQUENCE and TIME, so the same rule applies.

**Tests must prove each of these** (phase 5):

| Tampering | Result |
|---|---|
| alter a kept block, its CRCs fixed up | hash error when read |
| point MAP at another block, or at one from another signed release | hash error when read |
| drop a directory without DROPPABLE, or a file | ThinRuleError |
| drop anything from an archive with no marks | ThinRuleError |
| drop only part of a DROPPABLE directory | ThinRuleError |
| leave one chunk, dictionary or sub-index of a present entry out of MAP | ThinRuleError |
| add DROPPABLE to the index | ROOT_HASH fails |
| point THIN's ROOT at another publisher's SIGNATURE | not signed by the caller's key |

And thin copies that **must be accepted**, since inferring presence from blocks would get each
wrong: the dropped and kept slices share a whole file; they share some chunks of a file; the
dropped slice has a symbolic link, an empty file, an empty directory or a file that is all holes;
the common part has an empty directory.

## 5. The writer: a bundle that thins well

### 5.1 `--slices=GLOB`

A new `zar` option names the directories that are slices, matched by name at any depth (Hira-V
passes `--slices='arch_*'`, which also matches `lib/x.lib/arch_RV64`). A directory inside a slice
is never itself a slice, whatever its name. The option does two things:

- **Permission:** it puts DROPPABLE on each slice directory, and on nothing else. This is how a
  publisher allows thinning; without it `zar` marks nothing.
- **Layout**, so that thinning costs few ranges:
  1. the head index (implied by `--slices`; one request then gets everything needed to plan);
  2. the **common region**: blocks of entries outside every slice, then blocks that more than one
     slice uses, or that a slice and the common part both use (deduplication's shared blocks);
  3. each slice's remaining blocks, together, slice after slice in sorted path order.

  So the blocks only one slice uses are one contiguous byte range, and keeping any set of slices
  never needs a block from the middle of a slice that was dropped.

The layout needs every block's users known before any is placed. `--head-index` already stages the
data in a temporary file; here the blocks are also reordered as they are copied out of it, so their
offsets are assigned then. The layout is only an optimization: any signed archive with DROPPABLE
marks can be thinned.

`--slices` without `--sign` is allowed, since an archive can be signed later with `rezar --sign`,
but it can't be thinned until it is. rezar must therefore lay out an archive that has marks in the
same way. `--slices` with `--solid` is an error: a solid archive can't be signed.

### 5.2 What `--slices` does not do

It does not decide which slices a machine wants, or that some slice must always remain (a floor
build, say). Those are the thinning tool's and the loader's decisions, not the publisher's
signature's. A publisher that does want one slice in every copy names the others in GLOB.

### 5.3 Reproducible

Two runs over the same input must give the same bytes, so that builds can be compared, release
syncs skip unchanged bundles, and clients can cache slices by hash. Entries are already sorted;
times are not fixed. Add `--mtime=SECONDS`, which stores that modification time for every entry
(and is an error with `--all-times`), as TODO.md "App bundles" item 2 asks. `SOURCE_DATE_EPOCH`
keeps setting only the signing time (`src/create_options.hpp`): making it change entry times too
would change the archives of everyone who sets it now. Check nothing else varies between runs
(thread scheduling in the compressor, dedup ordering, dictionary training).

## 6. Thinning

### 6.1 Locally: rezar

A **group** is the DROPPABLE directories that share a parent: the builds of one thing.

- `rezar --thin=NAME[,NAME...] -o THIN SOURCE`: the names are in order of preference. In each group,
  keep the **first** name on the list that the group has, and drop the others. Given more than
  once, keep what each list selects: `--thin=arch_RV64_x-ttbh,arch_RV64 --thin=arch_RV32` makes a
  copy for two kinds of machine.

  A group where nothing matches is an error that names it, and nothing is written: keeping only
  `arch_RV32_x-a25` must not silently remove every build of a library that has only `arch_RV32`.
  `--thin-allow-empty` permits it.

  One per group is enough, since a loader uses only the first slice it prefers; to keep more, give
  more lists.
- `rezar --thin-drop=PATH`: drop just this DROPPABLE directory. For anything else.
- Either copies blocks without decompressing (as rezar does), checking their hashes; rewrites their
  headers; writes THIN; and keeps the SIGNATURE and root index byte for byte. It refuses a source
  that isn't signed, or has no marks, saying which. If nothing would be dropped it says so, and the
  output is the source as it is.
- The output is reproducible: the same source and the same choice give the same bytes.
- **Thin of a thin:** the same commands on a thin source; the maps compose, and the dropped paths
  add up.
- `rezar --merge-thin -o OUT A B ...`: combine thin copies of **the same signed release** (their
  SIGNATURE payloads and root index blocks byte-identical; refuse otherwise). Only what every one of
  them dropped stays dropped. If that is nothing, OUT is an ordinary signed archive again: each
  block goes back to its logical offset, and the header and trailer point at the SIGNATURE, with no
  THIN. (It need not be the same bytes as the original, whose second copy of the index is gone.)
- **Any other edit** of a thin archive makes an ordinary one, of what is present, with a new root to
  sign, as rezar does now. It says that the source was thin.
- `unzar -t` on a thin archive tests everything present and says what is absent.

### 6.2 From a range source (HTTP)

The reader reads through a byte-range source: a file, or anything that can answer "bytes
`[a, b)`". Then:

1. **Head:** fetch the start of the archive: the zar header and everything before the base, which
   with `--slices` holds the head index and the SIGNATURE. `base_offset` in the zar header says how
   long that is; if the first fetch was shorter, fetch the rest. Verify the signature with the
   caller's keys, then ROOT_HASH.
2. **Plan:** walk the index for what is kept, collect every block needed, including shared blocks
   and dictionaries, and coalesce adjacent and nearly adjacent ones into ranges.
3. **Fetch** the ranges, checking each block's hash as it arrives, and write the thin archive as in
   6.1.

**Where blocks end.** The index has each block's offset, not its stored length, which is in the
block's header, out among the data. So the planner uses a bound: a block ends by the next offset
the index mentions, and by its offset + 32 + its chunk's uncompressed length, whichever is less.
`zar` never stores a chunk longer than it is uncompressed; FORMAT.md §4.2 should say that writers
should not. The excess is at most what compression saved on the last block of each range. If a
header then shows a longer block, fetch the rest of it.

**Tools.** No HTTP in zar, and no libcurl: `--plan` and the library's range source are enough, and
leave fetching to the application.

- `rezar --thin=... --plan SOURCE` prints the ranges to fetch, one `offset length` per line, as
  positions in the file. It reads only the head, so SOURCE may be just the head, downloaded.
- To assemble, the application writes the head and each range into a file at the positions they
  came from, leaving holes elsewhere, and runs `rezar --thin=... -o THIN` on it with the same
  choice. rezar must therefore need nothing outside the plan, the trailer included.

Tests must not need the network: a counting range source over a local file proves that only the
planned ranges were read, and that the blocks only one slice uses cost one range.

## 7. For Hira-V (not in this repository)

For the Hira-V side, later, and listed here so the format serves it: its kernel's zar reader,
`libunzar` and `zar.lib` need the THIN root chain, offset translation (a binary search over MAP),
absence by DROPPED, the open-time check and the two errors. Its loader already picks the first
slice that exists, so it needs nothing more to work, though it may want to report when a slice it
prefers was dropped (§4). Its build packs bundles with `--slices='arch_*'`. Its Sys-Update must
refuse a thin bundle that lacks every slice this machine can run.

## 8. Versioning

FORMAT.md §8, new entry:

- **0.7.0** — thin archives: the THIN block (§5.7), which as a root older readers reject, and the
  DROPPABLE field (§6.5), which older readers skip and which means nothing outside a thin archive.

## 9. Open questions

None. If one comes up while implementing this, ask before deciding. Settled in review
(2026-12-19):

1. **Thinning needs the publisher's permission** (§3.1).
2. **`unzar --require-full`** is wanted (§3.5).
3. **`--thin` keeps one slice per group** for each list (§6.1).

## 10. Changes from the first draft

- **Permission is opt-in.** The draft's KEEP and ATOMIC flags made everything droppable unless
  protected, so archives already signed could have been stripped and still verified. One mark,
  DROPPABLE, replaces both.
- **A field, not flag bits:** readers reject reserved entry flags.
- **Dropped paths are stated** in THIN, not inferred from missing blocks. Inference rejected valid
  thin copies when slices shared a block, or held symbolic links or empty files, and couldn't see a
  rule inside a missing sub-index.
- **THIN's SOURCE field is gone:** a URL or file name in the output would make it irreproducible.
- **Added:** overflow and alignment rules for MAP, the head before the base, bounds on block lengths
  for planning, how fetched ranges are assembled, protection against emptying a group, and
  `unzar --require-full`.
- **Removed:** built-in HTTP; keeping both copies of the index; `--slice-subindex`, since the writer
  has no sub-indexes yet (TODO.md), though the reader rules here cover them.
- **`SOURCE_DATE_EPOCH`** is left as it is; `--mtime` sets entry times.
