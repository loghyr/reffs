<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux retained-generation checksum provenance audit

Date: 2026-12-24. Bead: `ds-2imum`. Linux NFSD source is clean at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. Chunks draft is
`e597788be5336d9e013981427cf61ff0fec32e61`. This is read-only
source inspection; no Linux build or test ran in this work block.

## What the current records prove

The floor-4 payload record contains object ID, content CRC32C,
algorithm, checksum bytes, length and content, but no accepted guard,
owner triple or writer payload ID (`fs/nfsd/ffv2_store.h:371-382`).
The write path creates an entry with those missing fields, an assigned
generation, a new payload object ID and a payload offset, then copies
the **request** checksum into both WAL/result and payload
(`ffv2_store.c:5049-5082`). The current checksum validator covers
content bytes only (`:1428-1479`). Thus the payload frame alone does
not contain the canonical stored-header fields, and its current
checksum is not a stored-generation checksum.

The source *does* retain a joined metadata path. On cold replay,
`ffv2_replay_payload()` reads a payload at the WAL entry's offset and
checks object ID, content length and checksum metadata shape
(`:2739-2788`). `ffv2_replay_visible_entry()` also compares the WAL
result checksum fields with the payload, checks assigned generation
and guard writer, and builds a transaction containing payload object
ID, writer payload ID, owner triple and accepted guard
(`:2893-2985`). The transaction fields are listed at `:1798-1830`.
A visible snapshot copies these fields from its selected transaction
(`:6330-6350`). Superseded versions are still addressable through
the predecessor version lookup used by header inspection
(`:6396-6480`). This establishes a source-level route for joining a
retained payload to its **accepted** generation's metadata; it does
not prove a new canonical checksum format or all cold failure cases.

The current `nfsd_ffv2_payload_decode()` evaluates `content_valid`
with the payload-only checksum before a caller has joined the WAL
metadata (`:1575-1610`). A canonical stored check would need to use
the exact joined accepted-generation fields, while preserving the
independent frame/CRC and replay identity checks. Changing only the
payload-level checker would lack the owner and guard. The exact
coverage tag, readmission floor and older-reader refusal remain
unselected in `ds-8a65b`.

## Separate response-guard discrepancy

The published draft defines `cr_guard` as the data server's **current
CAS guard at CHUNK_READ time** (`cr_guard` definition near line 5944).
The store maintains `registration->guard` separately from
`registration->visible`. Replaying a new PREPARED write advances
`registration->guard` even while the predecessor remains visible
(`ffv2_store.c:2983-2997`). `nfsd_ffv2_store_read_snapshot()` copies
the visible transaction, including its older accepted guard, rather
than the current registration guard (`:6330-6388`); the prototype
read then transmits that copied guard (`ffv2_prototype.c:795-845`).

The existing KUnit fixture explicitly records this split: its header
observation sees generation **1** while its CHUNK_READ expectation
for the visible predecessor is generation **0**
(`ffv2_test.c:9793-9820`). I inspected that assertion; I did not run
the test. This is a source/test expectation mismatch with the
published `cr_guard` definition, not evidence of a live client failure.
It matters to checksum migration because a response checksum must
cover the guard actually transmitted, and a client may use that guard
as its next CAS condition. The existing test should be reconciled
with the draft before changing the response path.

No floor, wire behavior, source or runtime state changed for this
audit. A focused follow-up needs to specify how a snapshot presents
both a visible generation's accepted guard (for stored validation)
and the current CAS guard (for the response), then test the pending
successor case. It must preserve the source-pinned payload/WAL join
and prove old floor-4 bytes are refused or interpreted only under
their original coverage rule.
