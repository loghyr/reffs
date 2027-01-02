<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Canonical CHUNK checksum cutover: retained-format boundary

Date: 2026-12-24. Open Bead: `ds-8a65b`. This is a read-only design
boundary at Chunks `e597788be5336d9e013981427cf61ff0fec32e61`,
Reffs `8fdfa0cdd7742aef4cfbaddbe52015af73e2b6e0`, and Linux NFSD
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. The
[implementation audit](ffv2-published-checksum-implementation-audit-20261224.md)
maps the current payload-only paths. No checksum source, stored image,
runtime or accepted ref changed here.

## Conservative prototype policy

The first canonical-checksum implementation should use a **new,
explicitly versioned, empty private store** and homogeneous peers.
It should refuse an older payload-only store without deleting,
rewriting or substituting its bytes. This is a proposed test-only
cutover policy, not a claim that either current loader enforces it.
There is no wire capability negotiation for checksum-coverage version
in the inspected operation XDR, so a mixed old/new peer set must not
be admitted by inference from algorithm ID alone.

An offline conversion of old content is a separate task. For any
future conversion, first validate the old record under its **old**
payload-only meaning, then independently establish the accepted
generation's guard, owner, payload ID, effective length and payload,
and only then compute a new canonical stored checksum. If any required
field or predecessor is unavailable, preserve the old store and refuse
conversion. No request checksum can be reconstructed from a stored
generation, because it included the client's optional expected prior
guard rather than the newly assigned guard.

## Reffs boundary

Reffs V3 `chunk_store_header` stores one version tag for the metadata
file, and each `chunk_block_disk` stores one checksum algorithm/length/
value. The current DS writes the supplied request value there and
reads it back as the stored and response value. There is no coverage
tag and the data block is separate. A future format must distinguish
canonical stored values from V3 payload-only values, and must retain
the **accepted generation's** guard separately if current CAS state
can advance. The in-place payload plus one-current-record scheme does
not preserve a predecessor after an incomplete overwrite; the
[retained-generation design](ffv2-retained-generation-publication-design-20261224.md)
remains a prerequisite for a general repair/recovery claim.

A metadata version increment is a candidate mechanism, but it is not
by itself an old-reader exclusion proof. The current checked loader
refuses an unexpected version; the behavior of every older binary
permitted to access the same state directory must be verified, or an
external exclusive-version gate must bar them. The existing V3 bytes
and their failure records remain preserved through that proof.

## Linux NFSD boundary

Linux's payload record stores content, content CRC32C and one checksum
tag/value, but not the accepted guard or owner. The WAL/result record
and visible version carry the guard/owner identity and the same
checksum bytes. A canonical stored checksum therefore cannot be fully
validated from an isolated payload record; cold validation needs an
explicit, verified join to its WAL/visible-generation identity. The
separate content CRC32C can still check payload bytes before that
join, but is not a substitute for canonical stored-header validation.

The current superblock readmission floor is 4. Floor 5 appears in
this tree as a **private, syntax-only test floor**; its parser explicitly
does not grant custody or mutation. Reusing that number as a production
checksum floor would be an unreviewed semantic change. A future floor
and any record-version tag must distinguish every canonical record
from old payload-only records, preserve two-slot/cold-recovery ordering,
and make older recovery binaries refuse the new image rather than
selecting a stale lower-floor slot. This must be demonstrated on
disposable private copies before any format write is enabled.

## Source and evidence sequence

1. Implement a pure canonical serializer/checksum library in each
   peer without replacing existing wire or stored behavior. Compare
   independently derived request, stored and response byte vectors for
   checked/unchecked guards, repair, short final payload, synthetic
   `NOENT`, and `CHECKSUM_ALG_NONE`.
2. Specify and test the new Reffs metadata version and Linux floor/
   record discriminators on private stores, including old-reader
   rejection, interrupted publication and both old/new cold
   readmission. Keep old stores unchanged and refuse ambiguous mixes.
3. Only after the format boundary is proven, connect request
   validation, assignment of the stored guard, durable stored checksum
   publication, read-time stored validation, and response checksum
   construction in that order. A response guard change alone must not
   alter the retained generation checksum.
4. Qualify compatible PS/DS and NFSD paths separately, then together.
   Live services, successful locks, repair activation and promotion
   remain separate gates.

Unresolved implementation choices: the exact new Reffs header/record
layout, Linux floor and record tagging, the old-binary set to test,
whether a real retained-data migration is required beyond refusal,
and how the Reffs predecessor is retained. This packet does not
authorize a format write or claim a complete cutover design.
