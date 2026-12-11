# EZFA3FS transactional format

This document describes the 32 MiB EZFA3FS format implemented by application
version **0.57.0**. Newly formatted standard filesystems use experimental
format **0.5.0**; newly formatted slotted direct-boot filesystems use
experimental format **0.6.0**. The older **0.1.0** and **0.2.0** revisions are
not supported.

EZFA3FS is an independent indexed filesystem for EZ-Flash Advance III NOR flash. It is not FAT, has no partition table, and does not use the original EZ3 menu or ROM patching. All multibyte integers are little-endian.

## Flash geometry

An image is exactly 33,554,432 bytes: 512 logical blocks of 65,536 bytes.

The physical erase geometry is asymmetric:

- Logical block 0 consists of eight 8 KiB erase sectors.
- Logical blocks 1 through 510 each use one 64 KiB erase sector.
- Logical block 511 consists of eight 8 KiB erase sectors.

Allocation and manifests use logical blocks. The cartridge adapter translates erase operations on blocks 0 and 511 into physical sector commands. Programming remains one capture-proven 64 KiB transaction per logical block, including blocks 0 and 511.

## Layouts

Standard layout:

| Blocks | Purpose |
|---:|---|
| 0 and 1 | Alternating metadata superblocks |
| 2 through 511 | File data and erased free space |

Its magic is `EZFA3FS\0`, major `0`, minor `3`.

Direct-boot layout:

| Blocks | Purpose |
|---:|---|
| 0 through `boot_slot_blocks - 1` | Reserved boot-ROM slot |
| `boot_slot_blocks` through 509 | Other file data and free space |
| 510 and 511 | Alternating metadata superblocks |

Its magic is `EZFA3DB\0`, major `0`, minor `4`. An empty direct-boot format initially
reserves one provisional 64 KiB block. Installing the first ROM or a
replacement resizes the slot to exactly the ROM's rounded-up logical block
count. On open, the immutable ROM extent also normalizes oversized reservations
written by earlier application versions. The slot can grow toward block 509
while the required blocks are available; shrinking releases the unused tail as
reclaimable filesystem space.

## Superblock

Each metadata block starts with this 32-byte header:

| Offset | Size | Meaning |
|---:|---:|---|
| `0x00` | 8 | Layout magic |
| `0x08` | 2 | Major version, `0` |
| `0x0A` | 2 | Layout minor version |
| `0x0C` | 8 | Monotonically increasing generation |
| `0x14` | 4 | Manifest length |
| `0x18` | 4 | Manifest CRC32 |
| `0x1C` | 4 | Commit marker |

The manifest begins at `0x20`; unused bytes remain `0xFF`. Cartridge commits normally program and verify only the required metadata prefix rounded to the writer's 8 KiB granularity. Direct-boot superblock 511 is the split top boot block and is therefore erased and programmed as one complete 64 KiB block.

On open, both layout-appropriate superblocks are inspected. A candidate is valid only when its magic, version, bounds, commit marker, manifest CRC32, entries, and allocation invariants pass. The valid candidate with the greatest generation is active.

## Manifest

A standard manifest begins with one 32-bit entry count. A direct-boot manifest begins with a 32-bit boot-slot size followed by the 32-bit entry count.

Revisions 0.3.0 and 0.4.0 use a 48-byte fixed entry header followed by its
UTF-8 path:

| Offset | Size | Meaning |
|---:|---:|---|
| `0x00` | 2 | Path length |
| `0x02` | 1 | Flags; bit 0 marks a directory, bit 1 marks packed storage |
| `0x03` | 1 | Reserved |
| `0x04` | 8 | File size |
| `0x0C` | 8 | Modification time as Unix seconds |
| `0x14` | 4 | File CRC32 |
| `0x18` | 4 | First logical data block |
| `0x1C` | 4 | Logical block count |
| `0x20` | 8 | Packed-block generation, or zero for a dedicated extent |
| `0x28` | 4 | Packed record identifier, or zero for a dedicated extent |
| `0x2C` | 4 | Packed record header offset, or zero for a dedicated extent |
| `0x30` | variable | UTF-8 path |

Directories have no data extent. Empty regular files also use no blocks.
Dedicated extents must be in the layout's data region, large enough for the
declared size, and non-overlapping. A packed entry references exactly one
shared block and must describe a non-empty file no larger than ~64 KiB (65440 bytes).

## Packed blocks

Small-file records share a validated 64-KiB block. Its 64-byte header is:

| Offset | Size | Meaning |
|---:|---:|---|
| `0x00` | 8 | Magic `EZ3PACK\0` |
| `0x08` | 4 | Packed-block encoding version, `1` |
| `0x0C` | 8 | Packed-block generation |
| `0x14` | 4 | Record count |
| `0x18` | 4 | Used length including the header |
| `0x1C` | 4 | CRC32 of encoded records |
| `0x20` | 4 | Header CRC32, calculated with this field zero |
| `0x24` | 28 | Zero-filled reserved bytes |

Records begin at `0x40`. Each has a 32-byte header followed by its contents
and enough padding to align the next record to eight bytes:

| Offset | Size | Meaning |
|---:|---:|---|
| `0x00` | 4 | Nonzero record identifier |
| `0x04` | 4 | Content length |
| `0x08` | 4 | Content CRC32 |
| `0x0C` | 4 | Flags, currently zero |
| `0x10` | 8 | Modification time as Unix seconds |
| `0x18` | 8 | Reserved, zero |
| `0x20` | variable | File contents and alignment padding |

The manifest path stays outside the packed block, so rename and directory
moves do not rewrite contents. Reads accept a record only when its block,
generation, identifier, offset, size, modification time, and CRC all agree
with the manifest reference.

## Namespace rules

- Paths are relative UTF-8 strings separated by `/`.
- Leading or trailing `/`, empty components, `.`, and `..` are invalid.
- Paths are unique and cannot descend through a regular file.
- Parent directories must exist.
- Renaming a directory also renames its descendants in the committed manifest.

## Transactions and allocation

Data is copy-on-write. A new or replaced large file receives a contiguous
erased extent. Files from 1 byte through ~64 KiB (65440 bytes) are assigned packed records;
live records from an affected shared block are copied into replacement blocks.
One transaction combines all new packed blocks and dedicated extents into a
single program operation. Data is programmed and verified before metadata
refers to it. The new manifest is written to the inactive superblock with
generation `active + 1` and read back. Until that succeeds, the prior valid
generation remains authoritative.

Blocks dropped by a new generation become unreferenced garbage; they need not be erased during the metadata commit. Allocation prefers an erased contiguous extent. If none is large enough, the implementation can collect garbage and compact active files. Explicit maintenance before a large copy makes latency more predictable.

On devices that support in-place overwrite -- such as external USB disks -- the all-`0xFF` erased-state requirement does not apply: unreferenced blocks are reusable according to the manifest alone and are rewritten directly, without reading their content or erasing them first. On such devices space inspection and extent allocation perform no block I/O, and garbage collection reclaims nothing unless an active file must be relocated.

## Direct-boot rules

- The first persistent file must be a non-empty root-level `.gba` file.
- No directory may be committed before the boot ROM exists.
- The boot ROM begins at block 0 and may use at most blocks 0 through 509.
- The ROM is immutable while present; delete it before installing another.
- Deleting it erases only logical block 0, immediately invalidating the old GBA header and entry point.
- Installing its replacement erases stale blocks and programs the replacement in one writer session, then verifies programmed blocks before committing metadata. Retries resume at the first unverified block; stale blocks beyond a smaller replacement remain reserved and inaccessible.
- After deletion, the next persistent file must again be a non-empty root-level `.gba` file.
- Other files and directories live after the reserved slot.

An empty `.gba` created through FUSE is transient and is not committed until it contains data and its final handle is released.

## Verification and recovery

Verification checks image size, versions, both superblocks, generation selection, manifest CRC32, entries, namespace hierarchy, reserved ranges, extent bounds and overlap, and every regular-file CRC32. SHA-256 is not stored; extract a file and use `shasum -a 256` for cryptographic comparison.

Standalone cartridge erases and all programmed data are verified by readback. Direct-boot data and metadata replacement keep erase and programming contiguous, so final program verification also verifies the resulting erased-and-reprogrammed blocks. Transient USB reads, writes, or writer failures are retried up to three times, with writer reinitialization and mapping restoration when possible. Programming sessions reproduce the capture-derived three-poll writer activation after manager probing. If a mounted mutation cannot be verified, later mutations are rejected until remounting. The last committed superblock is the recovery point.

## Space management

`gc` erases programmed blocks not referenced by the active manifest. `compact`
first combines live records when multiple packed blocks can occupy fewer
replacement blocks, then relocates dedicated extents to create a larger
contiguous erased region. Both operations preserve copy-on-write ordering and
leave a direct-boot ROM fixed at block zero.

`space` and `card-space` report active data, erased reusable blocks, unreferenced programmed blocks, potentially available space, largest current and post-GC extents, fragmentation, and whether collection is recommended. Cartridge GC and compaction require an unmounted filesystem and confirmation.

## Cartridge mounts and FUSE

A read-only cartridge mount pulls and verifies a complete snapshot. A writable mount opens from metadata and performs direct block transactions; optional `--verify` performs a full allocation scan first.

Reads use a lazy verified cache, refreshed after program and invalidated after erase. It can grow to all 512 blocks (32 MiB) if every block is accessed.

FUSE stages ordinary file writes in host memory and queues dirty releases for
a one-second multi-file transaction window. `flush` reports health. By default,
`fsync` immediately programs and verifies queued data; the explicit writable
mount option `--relaxed-sync` acknowledges `fsync` after queueing and relies on
the idle deadline or clean unmount for durability.

Directories report mode `0755`, files `0644`. Unsupported ownership, mode, flags, timestamp-setting, and extended attributes are accepted as compatibility no-ops. `.DS_Store` and `._*` files live in a transient in-memory Finder overlay and never enter the manifest.

## Commands

Image operations:

```text
format, info, list, verify, mkdir, put, get, rm, rmdir,
gc, compact, space, mount
```

Cartridge operations:

```text
card-mount, card-pull, card-write, card-info, card-gc,
card-compact, card-space
```

Raw diagnostics:

```text
card-read-block, card-erase-plan, card-erase-block,
card-program-block
```

`info IMAGE.ezfa3fs` and `card-info` select the newest valid metadata
generation and report its layout, exact format revision, packed-storage
capability, entry count, and active superblock. `card-info` reads metadata only;
it does not verify file contents or modify the cartridge.

Raw erase and program commands bypass allocation. Never use them on active data or metadata unless deliberately performing low-level recovery.

## Limits

- Cartridge storage is fixed at 32 MiB; image files may be formatted from 192 KiB up to the format's 32-bit block-address limit in 64-KiB block increments. Their filesystem capacity equals their file length. Images larger than 32 MiB are for image-based workflows and cannot be written to the cartridge.
- Files above ~64 KiB (65440 bytes) occupy contiguous 64 KiB logical extents; smaller non-empty files share packed blocks.
- The complete manifest must fit in one metadata block.
- Permissions, ownership, links, sparse files, persistent extended attributes, and persistent Finder metadata are unsupported.
- FAT and partition tools cannot mount the format.
- Direct boot is experimental and requires compatible external boot logic.
