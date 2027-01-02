<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux NFSD canonical checksum floor: old-reader audit

Date: 2026-12-25 UTC. Bead `ds-fq3gt`. Read-only Linux StGit tip
`9c74f9843a3dcd1f6ca0c48d0357624fcf714413`; published Chunks
draft `e597788be5336d9e013981427cf61ff0fec32e61`. No build,
test, private store, guest, wire operation or runtime path was changed.

## Existing floor and record meanings

The common record envelope remains `NFSD_FFV2_FORMAT_VERSION=2`.
The production superblock encoder/decoder recognizes floor 2,
lock-decision floor 3, and `NFSD_FFV2_READMIT_FLOOR=4`; it does not
admit floor 5. `NFSD_FFV2_SUPER5_TEST_FLOOR=5` has a private syntax
codec and KUnit vectors only. The floor-5 helper checks fields and
bytes, but its existence does not establish recovery custody or a
production format assignment.

The floor-4 payload record contains object ID, content CRC32C,
algorithm, checksum bytes, length and payload, without accepted
guard, owner triple or writer payload ID. The WAL/result entry and
replayed transaction hold those associated fields; replay compares
the WAL checksum fields with the payload before constructing the
visible version. `nfsd_ffv2_payload_decode()` currently assesses the
checksum against payload bytes before that WAL/transaction join.
Thus an isolated payload frame cannot validate the published
canonical stored-header checksum, and interpreting a floor-4 value
under that new coverage rule would be incorrect. The
[retained-provenance audit](ffv2-linux-retained-checksum-provenance-audit-20261224.md)
maps the join in more detail. The later dual-guard patch changes the
CHUNK_READ response CAS guard, not retained checksum coverage.

## What older-reader exclusion is and is not proved

At the current tip, `ffv2_store_read_super()` reads both slots. It
skips only a slot with a bad record CRC as a potentially torn
alternate; a valid-CRC slot rejected by `nfsd_ffv2_super_decode()`
stops the load rather than selecting an older alternate. The
production decoder rejects a floor outside 2/3/4. This is a
source-level fail-closed path for a *new* floor with the same
recognizable envelope and a valid CRC. It is not an executed
old-kernel proof or authority to write such a floor.

History matters. Before `ce984133e63c`, the inspected
`ffv2_store_read_super()` treated any failed decode as an invalid
slot and could choose the other valid slot. Commit
`42bb18617fd3` documents this older-reader risk and implements an
ordered, synchronized **two-slot** transition for the private
floor-4 readmission barrier. That floor-4 transition's KUnit cases
exercise its ordered writes and selected failure states. The same
source history does not by itself qualify a future canonical floor
or identify every kernel binary allowed to read the same four-file
store. An already running older process also needs explicit
exclusion; cold superblock logic alone is insufficient.

The private floor-5 pair/snapshot diagnostic code recognizes floor
5 for syntax analysis while keeping production readmission closed.
Its record number must not be silently reused as the canonical
checksum floor. A new floor, whether 5 after explicit reassignment
or another value, needs a reviewed relation to the existing test
codec and any retained private images.

## Cutover prerequisites

1. Inventory the exact old recovery kernels/binaries and the store
   identities they may access. Exclude active old readers and writers
   before any new-format publication. Preserve existing floor-4
   bytes and all STOP evidence.
2. Assign a distinct canonical-checksum floor and a record coverage
   discriminator. Define how payload, WAL/result and visible-version
   fields are joined to validate the accepted generation. Retain
   content CRC32C as a separate byte-integrity check; do not relabel
   the current payload-only checksum.
3. Establish a durable reader barrier across both super slots before
   any canonical payload/WAL append, and prove the transition's
   partial states against each permitted older reader on disposable
   private copies. A single upgraded slot with a legacy alternate
   cannot be assumed safe for pre-`ce984133e63c` readers.
4. Validate cold admission, interrupted publication, predecessor
   visibility, NONE and synthetic-hole handling, and exact
   restoration with independent source/config and output receipts.
   Keep successful locks, repair activation, guests and live runtime
   separate from this format proof.

This audit resolves neither the new format number nor the record
layout. It strengthens the existing `ds-8a65b` design gate. No
canonical checksum writer or new floor is authorized by this report.
