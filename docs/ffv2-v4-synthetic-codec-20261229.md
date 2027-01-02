<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Synthetic FFv2 canonical generation codec

This document describes `scripts/chunk_v4_model.py`, an **in-memory format
experiment**. It is not the Reffs on-disk format, a production reader, a
publication algorithm, a migration utility, or a claim that CHUNK_WRITE is
durable. It performs no file I/O and does not change `CHUNK_STORE_VERSION=3`.

The model pins big-endian fields to expose byte-layout and cold-selection
questions before production storage work. The object has a 132-byte fixed
header: eight-byte magic, 32-bit format version, 32-bit checksum-coverage
version, 32-bit header length, 16-byte store, superblock and file-birth
identities, 64-bit inode number, chunk index and generation ID, assigned
guard, full owner triple, payload ID, effective length, checksum algorithm,
and checksum length. The checksum
bytes and exact payload follow; a 32-byte SHA-256 digest covers all preceding
object bytes. The model's coverage version 1 means the split draft's
stored-generation canonical input, not legacy payload-only bytes.

The canonical input has the XDR-order assigned guard, owner, payload ID,
effective length, checksum algorithm and registered value length, zeroed
checksum value bytes, then exact raw payload bytes. It excludes payload XDR
framing. The model checks CRC32, CRC32C, Fletcher4, SHA256 and SHA512. NONE
can be parsed but cannot qualify a referenced object as verified. BLAKE3
is not implemented by this Python model, so an object using it is not
selectable here. The production C checksum helper has its own BLAKE3 support.

A manifest has a 96-byte fixed header with magic, version, coverage version,
store/superblock/file-birth identities, inode number, sequence, logical size
and entry count. Each 128-byte sorted entry names one index and up to three
generation IDs with exact
object SHA-256 digests: committed, private successor, and predecessor.
The manifest ends with its own SHA-256 digest. The model caps entries at
1,024 and payload at 4 MiB; the entry cap is only for small synthetic
fixtures and is not a proposed operational limit.

The cold selector validates every **present** slot and each referenced
object, including its canonical stored checksum and identity, before
choosing the highest sequence. A missing slot is tolerated if another
complete slot exists. A present invalid slot, cross-file pair, ambiguous
equal sequence, missing object, checksum mismatch, or unverifiable checksum
refuses selection. This deliberately strict refusal avoids silently
discarding a possibly acknowledged generation; it does not settle the
publication or replay rule for a real crash.

For an offline CHUNK_READ projection, `response_checksum()` decodes and
verifies the complete stored object first, then substitutes the chunk's
current returned guard while retaining the validated generation's owner,
payload ID, effective length, algorithm and payload. Thus a later CAS guard
may produce a different response checksum without rewriting the retained
generation's stored checksum. `synthetic_hole_checksum()` covers the draft's
zero guard, zero owner, zero payload ID and full zero-filled nominal payload;
it has no stored generation to verify. Both helpers refuse unsupported
algorithms; this model also refuses NONE when a positive checksum claim is
requested. A real CHUNK_READ must still validate returned state and geometry
against its active layout and session reply budget.

The synthetic tests use independent Reffs C-corpus CRC32 and SHA256 answers,
verify guard/owner/payload binding, and cover malformed, missing, changed,
ambiguous and cross-file references. The cold selector checks the complete
store, superblock, inode and file-birth identity across both present slots
and every referenced object. The model does **not** prove directory
sync ordering, stable reply semantics, old-process exclusion, file-birth
identity persistence in production, raw `i_db` route gating, V3 import,
mixed-peer
coverage agreement, or physical DS custody. Those remain prerequisites
before any new-format writer is connected.

A later fixture check uses literal XDR header words and separately calculated
CRC32C/Fletcher4 algorithms to pin stored and projected-response answers for
all five Python-supported digests (CRC32, CRC32C, Fletcher4, SHA256 and
SHA512). It also refuses a non-word-aligned Fletcher4 canonical input. This
extends checksum-shape evidence; it does not select a live algorithm or
change the deliberate NONE/BLAKE3 limitations above.
