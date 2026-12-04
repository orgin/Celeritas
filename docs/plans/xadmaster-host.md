# Plan: unpacking archives on the host (xadmaster.library)

Status: built on branch `xadmaster-host` (celxad.library 1, device
version 8). What was built differs from the plan below in one point, see
"Outcome". The rest of this document is the plan as written.

Decided (2026-12-03):
- **Way (a):** the host reads the archives (makes the file lists) and
  unpacks them; the library's own clients are the fallback.
- Host code in the QEMU tree, no separately loaded library.
- The guest part is a new `celxad.library`.
- A direct celfs path (section 9) gets its own plan if step 0 shows the
  write path dominates.

Changed after step 0 (2026-12-04): **only the decoding moves, plus the
LZX listing.** Step 0 measured `xadGetInfo` at 8-15 ms for every format on
archives of 600-750 entries, against seconds of unpacking, so making the
file lists on the host would not save anything noticeable while costing
most of the risk (section 13, "imitating closed clients"). The clients'
own listings stay, except LZX's: the active LZX client is the 68k LZX 1.7
in `LIBS:xad/` (not the internal 1.10), and its listing is replaced by a
native PPC copy in celxad.library, so no 68k code runs for LZX archives.
The listing is simple (31-byte headers) and is done in the guest; a host
round trip would cost more than it saves.

## Outcome (2026-12-04)

How it works now: celxad.library patches `xadGetInfoA`, `xadFileUnArcA`
and `xadFreeInfo` (SetMethod). An archive read by a checked client
version (LhA 1.14, LZX 1.7, Zip 1.12, GZip 1.12) from a file name, a file
handle or memory is recorded; `xadFileUnArcA` for a recorded archive runs
the library's own function with a copy of the client structure whose
`xc_UnArchive` sends the entry's packed bytes to the host
(`CA_REG_XAD`), checks the archive's CRC and only then writes through the
library. A refusal (damaged data, encryption, a method or case the host
does not do) puts the input back and runs the client's own `xc_UnArchive`.
The 68k LZX 1.7 client's `xc_GetInfo` and `xc_Free` are replaced by
native copies, used only when the 68k code's bytes match the checked
version (CRC of both functions). Tar is not touched: it does no decoding
(0.27 s for 74 MB).

Exactness: `xadcmp` prints every field of the file list (private data
included), and unpacks every entry to memory, a file, a file handle and a
hook, with progress calls, breaks and short buffers. Off (stock) and on
(celxad) outputs are identical for the 53-archive corpus (damaged,
truncated, encrypted, multi-member, streamed and unusual archives
included) and for 47 LZX archives: 5 made here, 6 damaged copies and 36
real ones from OS4Depot (1866 entries), with the native listing used for
every one of them (68k listing: 0). `tests/celeritas-xad/xadtest` checks
the host decoders alone against the archives' CRCs: 11737 entries of real
archives, the 10 failures are the damaged files.
Stock behaviour met on the way, kept as it is: Zip 1.12 gives a BZip2
entry an invalid `xfi_EntryInfo` (0x20); a streamed Zip entry has the size
4294967295 and a damaged gzip trailer a size of 2.9 GB, so a program
unpacking those to memory needs that much memory first.

Timings (`xadtime`, the 74 MB tree of 595 files; seconds for unpacking
every entry to memory / RAM: / the system disk; `xadGetInfo` unchanged at
5-15 ms):

| Archive | Stock | celxad | Faster |
| --- | --- | --- | --- |
| LZX (68k LZX 1.7) | 30.6 / 31.3 / 30.8 | 0.83 / 1.08 / 0.94 | 33-37x |
| LhA lh5 | 7.76 / 7.23 / 7.04 | 1.10 / 1.29 / 1.09 | 5.6-7.1x |
| LhA lh7 | 6.56 / 6.84 / 6.72 | 1.06 / 1.30 / 1.13 | 5.3-6.2x |
| Zip (deflate) | 2.80 / 3.06 / 2.82 | 0.69 / 0.90 / 0.69 | 3.4-4.1x |
| tar.gz (one 75 MB gzip entry) | 2.63 / 2.61 / 2.48 | 0.50 / 0.42 / 0.37 | 5.3-6.7x |
| 684 small files, LhA (3.9 MB) | 0.59 / 0.72 / 0.56 | 0.48 / 0.65 / 0.48 | 1.1-1.2x |
| 684 small files, Zip (3.9 MB) | 0.24 / 0.53 / 0.37 | 0.23 / 0.51 / 0.36 | about 1x |

As expected in section 13, archives of many small files gain little: the
time goes to creating the files. The celfs path (section 9) is not needed
for the large archives either (RAM: and disk are within 0.3 s of memory),
so it was not planned.

Goal: LhA, LZX, Zip, gzip and tar.gz archives opened and unpacked through
AmigaOS 4's xadmaster.library run faster on Celeritas, with exactly the
results the library gives today. Programs (UnArc, xad2lha, XAD-filesystem,
...) stay unmodified; the same disk boots on standard QEMU.

## 1. What is installed (research, 2026-12-03)

The test system's `LIBS:xadmaster.library` is **13.2 (17.12.2016), "AmigaOS 4
BETA (LGPL)"**, 391,836 bytes, PPC ELF with relocations. Its internal
clients, read from the `xadClient` structures in `.rodata`:

| Client | Version | ID | Source available? |
| --- | --- | --- | --- |
| LhA (+ LhA SFX, MS-EXE, C64 SFX) | 1.14 | 5007 | decoder only: MacPaw libxad `LhA.c` 1.13 has `LhA_Decrunch` and the Savage client, not the LhA file client |
| LZX | 1.10 | 5002 | no |
| Zip (+ MS-EXE, WinZip MS-EXE) | 1.12 | 5016 | no |
| GZip (+ SFX) | 1.12 | 5018 | no |
| Tar | 1.11 | 5000 | yes: libxad `Tar.c` 1.11 (21.02.2004), the same version |

The Zip client knows stored, shrunk, reduced 1-4, imploded and deflated;
the library has its own inflate (it does not use z.library). `LIBS:xad/`
also holds a 68k **LZX 1.7** (02.10.2000) besides the internal LZX 1.10;
which of the two the library picks is checked in step 1.

How 13.2 works (disassembly of the library, matching libxad's `info.c` and
`fileunarc.c`):

- The varargs functions (`xadGetInfo`, `xadFileUnArc`, ...) call the
  tag-list functions **through the interface** (`Self->xadGetInfoA` at
  0x64, `Self->xadFileUnArcA` at 0x70). SetMethod on the `...A` entries
  catches both.
- `xadGetInfoA` sets up the input (file, handle, memory, splits, hooks),
  reads the first bytes, calls **`Self->xadRecogFileA`** (0x5c, through the
  interface), stores the result in `ai->xai_Client`, and calls its
  **`xc_GetInfo(ai, IxadMaster)`** (field offset 32) after exec's native
  check. On an error it calls `Self->xadFreeInfo` (0x6c).
- `xadFileUnArcA` sets up the output, seeks to `xfi_DataPos` when
  `XADFIF_SEEKDATAPOS` is set, and calls
  **`ai->xai_Client->xc_UnArchive(ai, IxadMaster)`** (offset 36); then it
  closes the output, deleting partial files unless `XAD_NOKILLPARTIAL`.
- Clients read with `xadHookAccess(XADAC_READ / INPUTSEEK)`, add entries
  with `xadAddFileEntryA`, convert with `xadConvertDates`,
  `xadConvertProtection`, `xadConvertName`, and write with
  `xadHookAccess(XADAC_WRITE)`; the library's write path does the output
  kind, the progress hook and user break.

How programs call it: XAD-filesystem does `xadGetInfo(XAD_INFILEHANDLE)`,
then per file `xadFileUnArc(XAD_OUTFILEHANDLE, XAD_ENTRYNUMBER)`; UnArc
and xad2lha use `XAD_INFILENAME` / `XAD_OUTFILENAME` with
`XAD_MAKEDIRECTORY`, `XAD_OVERWRITE` and a progress hook.

## 2. The approach

The host takes the place of a client, at the points where the library
calls its clients. It does both of a client's jobs:

- **reading the archive** (`xc_GetInfo`): the headers are parsed on the
  host, and the guest builds the file list with the library's own
  functions, exactly as the client builds it;
- **unpacking an entry** (`xc_UnArchive`): the host decodes, the guest
  writes the result through the library.

Everything around the client stays the library's: input and output set-up,
recognition (which client, including the 68k clients and priorities),
entry numbering, progress hooks, error handling and freeing.

**One owner per archive.** At `xc_GetInfo` time, either the host takes the
archive or the original client does. The guest part keeps a table of the
archives (`ai`) the host owns; every later call for that archive goes to
the same side. A host-owned archive's objects are **identical** to the
ones the client would make, including the client's private data
(`xfi_PrivateInfo`, `xai_PrivateClient`). So the original client can take
over any single call (a late refusal) without starting over, and freeing
is the library's own.

The alternative not taken, (b), would have kept the client's `xc_GetInfo`
and moved only the decoding. (a) also moves the parsing, so opening and
listing archives (XAD-filesystem, UnArc's list) gets faster too, at the
cost of making five clients' file lists exactly on the host.

## 3. The hook points

Nothing in xadmaster.library is written to (its client structures are in
its read-only segment). The guest part works with **copies of the client
structures** in its own memory, identical to the originals except for
three function fields (`xc_GetInfo`, `xc_UnArchive`, `xc_Free`), and puts
them in `ai->xai_Client` only while a patched call runs. At rest, every
`ai` has the original client pointer, so a program sees nothing different.

Four SetMethod patches on the xadmaster interface:

1. **`xadGetInfoA`.** Looks at the tags: for `XAD_INFILENAME`,
   `XAD_INFILEHANDLE`, `XAD_INMEMORY` and `XAD_INSPLITTED` of those, and
   without `XAD_CLIENT`, it marks this task as "in a host-capable GetInfo"
   and calls the original. Afterwards it puts `ai->xai_Client` back to the
   original client and clears the mark. Hooks (`XAD_INHOOK`), stream
   inputs (`XAD_ARCHIVEINFO`) and disk inputs go straight to the original.
2. **`xadRecogFileA`.** Calls the original. Only when this task is marked
   and the result is a verified client (identifier **and**
   `xc_ClientVersion.xc_ClientRevision` exactly, e.g. LhA 1.14), it returns
   that client's copy instead. The library then stores the copy in
   `ai->xai_Client` and calls the copy's `xc_GetInfo`, which is the
   guest part's (section 5). A direct `xadRecogFile` call from a program
   always gets the original answer.
3. **`xadFileUnArcA`.** For a host-owned `ai`, puts the copy into
   `ai->xai_Client`, calls the original, and puts the original back (also
   on errors). The library then calls the copy's `xc_UnArchive`.
4. **`xadFreeInfo`.** Drops the host's session for `ai` and removes it
   from the table, then calls the original (which calls the client's own
   `xc_Free` and frees the objects, as they are the client's own kind).

`xadGetDiskInfo`, `xadDiskUnArc`, `xadDiskFileUnArcA` and the rest stay
original. A different xadmaster version means no patches; a client version
that is not verified means the original client.

## 4. Exactness by imitation: the client trace

To make the same objects as a client, the guest part repeats the client's
**calls into the library** with the host's values. Step 1 records them:
a trace tool patches every xadmaster interface function, runs each
client's `xc_GetInfo` and `xc_UnArchive` over the corpus, and logs each
call with its arguments and tags (`xadAllocObject` sizes,
`xadAddFileEntryA` tags, `xadConvertDates` / `xadConvertProtection` /
`xadConvertName` inputs, `xadHookAccess` reads, seeks and write sizes),
plus a dump of each resulting object (`xadFileInfo` fields, strings,
special info, private data bytes) and `ai` fields.

From the trace:

- the host's parser returns, per entry, the **raw values** the client
  passes to the library (MS-DOS or Unix time, attribute bits, raw name
  bytes, comment) and the private data;
- the guest makes the **same library calls** with them, so dates,
  protection bits and name charset come from the library's own
  conversions; entries are added with `xadAddFileEntryA` and the same tags
  (entry numbers, order and the `XADPMODE_NEWENTRY` progress calls are the
  library's);
- the reads and seeks a client does at GetInfo are known, so the guest
  can end with the input position where the client leaves it.

Where the trace shows something the guest cannot repeat exactly, that
case is refused (the client does it).

## 5. Per call

### `xc_GetInfo` (the copy's)

1. Opens a host session for `ai` and the format.
2. **Pull protocol:** the host asks for input ("bytes at offset X, length
   N"); the guest reads them with `xadHookAccess(XADAC_INPUTSEEK / READ)`
   and feeds them, until the host has parsed the whole archive. The host
   asks only for what a client reads (headers, a Zip central directory),
   not the packed data. Requests are batched (many small headers per
   round trip).
3. The host returns either a **refusal** (anything it does not parse
   exactly as the client: unknown header levels or extra fields, damaged
   headers, encryption it cannot describe, sizes over the limits), or the
   entry list in a compact form.
4. On a refusal: the guest seeks the input back to where it was and calls
   the original client's `xc_GetInfo`; the archive is original-owned. No
   object was made yet.
5. Otherwise: the guest makes the objects and calls (section 4), records
   the `ai` as host-owned, and returns what the client returns.

### `xc_UnArchive` (the copy's)

1. The host knows each entry's method, sizes and CRC from its parse. It
   refuses what the client would treat specially (encrypted entries,
   methods not done on the host); then the original client's
   `xc_UnArchive` runs with the same arguments, on the identical objects.
2. The guest reads the packed bytes with `XADAC_READ` in 1 MB pieces and
   feeds them; the host decodes them in time-limited requests (section 7).
3. The host keeps the decoded entry until it is complete, of the expected
   size and with the archive's CRC. Anything else (decoder complaint,
   wrong CRC, too large) is a refusal: the guest seeks the input back and
   calls the original `xc_UnArchive`, before a byte was written. Damaged
   data therefore gives exactly the client's errors and partial output.
4. On success the guest writes the data with `XADAC_WRITE` in the
   client's own piece sizes (from the trace), so output kinds, progress
   calls, user break (`XADERR_BREAK`) and too-small memory buffers behave
   as the library's. It returns the client's success value or the write
   error unchanged.

### `xc_Free` (the copy's)

Calls the original client's `xc_Free` (the private data is the client's
own) and drops the host session.

## 6. Per format

| Format | Host parses | Host decodes | Decoder and licence |
| --- | --- | --- | --- |
| LhA 1.14 | header levels 0-2 (3 if the client knows it), Amiga extensions (comments after the name, protection), directories, `-lhd-` | `-lh5-`, `-lh6-`, `-lh7-`; later `-lh4-`, `-lh1-`, `-lzs-`, `-lz5-`, `-pm*-` if they pay; `-lh0-` stored | libxad's `LhA_Decrunch` (the client's own code family) |
| LZX 1.10 | file headers, merged groups, comments, protection | packed groups (mode 2); stored (mode 0) | own Amiga LZX decoder (about 500 lines); the host decodes a group once per session and serves each member's slice |
| Zip 1.12 | as the client does (central directory or local headers, from the trace); extra fields it reads | deflated; stored; shrunk/reduced/imploded stay with the client | zlib raw inflate (QEMU links zlib already) |
| GZip 1.12 | header (name, time, comment, flags), the `.tgz` to `.tar` name, trailer | the deflate stream; multi-member as the client does it (step 1) | zlib |
| tar.gz | as GZip: one entry `*.tar` | as GZip | zlib |
| Tar 1.11 | ustar/GNU headers, long names, links | nothing to decode: stored data | libxad `Tar.c` 1.11 logic |

**Licences.** libxad is LGPL 2.1. Section 3 of LGPL 2.1 allows applying the
GPL to a copy, so its Tar 1.11 code and the LhA decoder can go into the
QEMU tree as GPL-2.0-or-later code, with a notice of where they come from.
Everything else is written for Celeritas (GPL-2.0-or-later) or comes from
zlib. No separately loaded library is needed. `CELERITAS_XAD=0` turns the
feature off.

Open risk: an original client that gives an error on a valid archive (a
decoder or parser bug). The host would succeed where the library fails.
The corpus looks for this; if found, the host refuses that case for that
client version.

## 7. Device interface: celeritas-accel version 8

New register `CA_REG_XAD` (0x2c), capability `CA_CAP_XAD` (bit 6),
`CA_I_XAD` counter in `CAInfo`, `CELERITAS_XAD=0` switch. The register
takes the guest virtual address of a `struct CAXad`, done before the write
returns, like `CA_REG_ZLIB`:

| Word | Name | Meaning |
| --- | --- | --- |
| 0 | `CA_XD_OP` | `OPEN`, `FEED`, `PARSE`, `ENTRIES`, `DECODE`, `READ`, `CLOSE` |
| 1 | `CA_XD_STATUS` | `CA_DONE`, `CA_REFUSED`, `CA_XD_MORE` (call again), `CA_XD_NEED` (feed the bytes asked for) |
| 2 | `CA_XD_SESSION` | session id (from `OPEN`) |
| 3 | `CA_XD_FORMAT` | `CA_XF_LHA`, `CA_XF_LZX`, `CA_XF_ZIP`, `CA_XF_GZIP`, `CA_XF_TAR`, with the client version the guest found |
| 4 | `CA_XD_ENTRY` | entry index (DECODE, READ) |
| 5 | `CA_XD_BUF` | guest address: input to feed, entry records to fill, or output buffer |
| 6 | `CA_XD_LEN` | bytes |
| 7-8 | `CA_XD_POS` | 64-bit: input offset the host needs (NEED) or the offset of a READ |
| 9-10 | `CA_XD_INSIZE` | 64-bit: archive size (OPEN) |
| 11 | `CA_XD_COUNT` | entries (PARSE result) |

`ENTRIES` fills a guest buffer with fixed-size entry records (raw values
and offsets into a string area: name, comment, link, private data). Each
`PARSE` or `DECODE` request works for at most about 5 ms of host time and
returns `CA_XD_MORE` or `CA_XD_NEED` until done. The AmigaOne guest has one
CPU and the register write blocks it (the accel window is lock-free, so
only that vCPU waits); short requests keep interrupts, the pointer and
other tasks running. No host threads. At most 16 sessions; host memory per
decoded entry limited (`CELERITAS_XAD_MAXMB`, default 1024); everything
dropped at `CLOSE`, device reset and a new boot.

## 8. Data path

Packed data crosses once (guest read, then a host copy), decoded data once
(host to a guest buffer, then the library's write). Headers cross in
batched NEED rounds. All are memory copies; the gain is the parsing and
decoding that run under emulation today.

## 9. celfs: both ends on the host

When input and output are both celfs files the host could read the archive
and write the files itself, saving the guest copies. That needs the accel
and celfs devices to share file identities and stay coherent with the
celfs handler's state. If step 0 shows the write path is a large share of
the time, this gets its own plan. Plain Tar gains mainly from this.

## 10. Exactness proof: the comparison tool

`xadcmp` (guest, `amigaos/guest/xadcmp.c`): for each archive in a list,
`xadGetInfo` then every entry through each output kind (memory, file name,
file handle, out hook), writing one canonical text line per item:

- the archive: client name, version, `xai_Flags`, `xai_InSize`, the input
  position after GetInfo, error;
- each entry, **every field** of `xadFileInfo` (pointers replaced by what
  they point to): number, name bytes, comment, link, sizes, flags,
  protection, `xadDate`, `xfi_DataPos`, special info, and the private data
  bytes (`XAD_OBJPRIVINFOSIZE`); `xai_PrivateClient` contents;
- the progress-hook calls during GetInfo (modes, counts);
- each unpack: error, `xai_OutSize`, SHA-256 of the data, the progress-hook
  and out-hook call sequence;
- with a progress hook that breaks at the n-th call: error and bytes
  written;
- mixed runs: host-owned archive with one entry forced to the client (a
  test switch in celxad), to prove late refusals.

Runs: the same Celeritas with `CELERITAS_XAD=0`, then on; the host diff of
the two must be empty. Once also on standard QEMU. `celeritasprobe` shows
`CA_I_XAD` so a run proves the host was used.

Corpus (in a scratch directory, not in the repository):

- made on Linux: LHa for UNIX `-lh5/6/7` and header levels 0/1/2, every
  gzip level, multi-member gzip, gzip with name/comment/extra fields,
  Info-ZIP levels, stored, data descriptors, encrypted, Unicode names,
  7-Zip-made zip, tar ustar/GNU/pax, long names, links, their .tgz;
- made in the guest: LhA and LZX archives of real file trees (comments,
  protection bits, merged groups), xad2lha output;
- real-world archives (Aminet LhA/LZX, zips), large and small;
- damaged copies: truncated, bit flips in data, headers and CRC fields.

## 11. Measure first (step 0)

Before building, on the current Celeritas (idle guest, `timeit`), with a
small `xadtime` program:

- per format, a large archive (about 50-100 MB unpacked: LhA lh5 and lh7,
  LZX, Zip deflate, gzip, tar.gz) and an archive of many small files:
  time of `xadGetInfo` alone, then `xadFileUnArc` of every entry to
  memory, to RAM: and to a celfs volume;
- the same on the host natively (`lha`, `gzip`, `unzip`, an LZX decoder);
- the kprof plugin for the share of xadmaster's own code in the busy time.

Earlier figures suggest what to expect: "LhA extract" of SYS:Fonts takes
1.22 s on Celeritas against 0.24 s natively, and the program's own
computing is 67-88 % of the busy time. Decision rule: a format's parsing
or decoding is built only when the host saves at least about half of that
part's time on the measured archives.

## 12. Steps and sizes

| Step | Work | Size |
| --- | --- | --- |
| 0 | `xadtime`, large and many-file archives, measurements per format and per part (GetInfo, unpack); go / no-go | 0.5-1 day |
| 1 | Trace tool and object dumps for the five clients over the corpus; active LZX client; GZip multi-member and Zip behaviour | 2-3 days |
| 2 | `xadcmp` + corpus + host diff script; baseline runs on the original | 1-2 days |
| 3 | Device version 8: `CA_REG_XAD`, sessions, NEED/MORE protocol, entry records; GZip and tar.gz first (one entry, zlib) | about 600 lines, 2 days |
| 4 | `celxad.library`: the four patches, client copies, owner table, the copies' GetInfo/UnArchive/Free, replaying the traced calls | about 1000 lines, 2-3 days |
| 5 | GZip and tar.gz comparison until the diff is empty | 1 day |
| 6 | Zip: parser + deflate; comparison | about 600 lines, 2 days |
| 7 | LhA: parser + lh decoder; comparison | about 900 lines, 2-3 days |
| 8 | LZX: parser + decoder with group cache; comparison | about 900 lines, 2-3 days |
| 9 | Tar: parser (the libxad 1.11 logic); comparison | about 400 lines, 1 day |
| 10 | Docs (`reference.md`, `development.md`), Celeritas.lha, Kickstart zips, `celeritasprobe` count | 0.5 day |

About 16-22 days in all. GZip first: one entry, simple headers, zlib is
exact, so it proves the hook points, the owner table and the data path
with the least parser code. Each later format comes only if step 0 says it
pays; Tar last, since only its parsing moves.

`celxad.library` is started by CelProbe like celdt. It opens
xadmaster.library at boot and keeps it open, so the patched interface
stays (about 400 KB of RAM while installed). Without the device, or with
`CA_CAP_XAD` off, it does not start.

## 13. Risks

- **Imitating closed clients.** The file lists must match five clients
  whose source (except Tar) is not public. Mitigated by the trace (the
  guest repeats the client's own library calls) and by the byte-level
  comparison, including private data; anything not matched is refused.
  This is the largest part of the work.
- **Private data** (`xfi_PrivateInfo`, `xai_PrivateClient`, LZX group
  state) must be identical so that the client can take over late. If a
  client keeps pointers or caches there that the host cannot reproduce,
  that client's late refusals are impossible: then the host must refuse
  at GetInfo every archive it might later refuse.
- **Progress-hook call pattern**: matched by writing in the client's piece
  sizes; if a client's pattern cannot be matched, the files, sizes and
  errors still are, and the difference is written down.
- **Input rewind after a refusal** relies on `XADAC_INPUTSEEK`; only
  file, handle, memory and split inputs are host-capable, and step 2 tests
  rewinding for each.
- **Client bugs** where the original fails on a valid archive (section 6).
- **Guest stalls** are bounded by the 5 ms slices.
- **Little gain** for archives of many small files (file creation
  dominates); step 0 shows it.
- **Another xadmaster or client version** (an update from OS4Depot)
  switches the patch or that client off until it is verified.
