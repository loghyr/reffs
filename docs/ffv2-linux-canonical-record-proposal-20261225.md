<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux NFSD canonical CHUNK record proposal for a new empty root

Design-only proposal for blocked `ds-8a65b`. Source pins: Linux NFSD StGit `af551f77546e743d3da0e46ce530cb9913723911`, Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. Proposed values below are private-format candidates for review, **not assigned or implemented**. No source, disk, build, test, service or accepted ref changes were made.

## Current seam

The current super record carries `format_floor`; floor 4 is production readmission, while floor 5 is private syntax-only. The explicit codec uses WAL ENTRY family 3, a 540-byte record with result checksum and accepted result guard, and payload DATA type 1, whose 136-byte fixed header contains a checksum over payload bytes only. A separate content CRC32C and frame-header CRC protect the payload frame. WAL replay compares its result checksum metadata with the payload's metadata. `nfsd_ffv2_visible_chunk` already exposes a version's guard separately from `current_guard_*` copied from the registration. None of those fields tags the existing digest as canonical stored coverage.

## Candidate floor and record map

| Domain | Candidate encoding | Required meaning |
| --- | --- | --- |
| Super | `format_floor = 6` in **both** durable super slots, retaining the existing version-2 envelope, slot CRC and 4096-byte slot size. | Signals an initially empty canonical-only root. No floor-4 WAL ENTRY or payload DATA record is admitted as a stored generation. Floor 5 keeps its syntax-only meaning. A one-slot transition admits no canonical append. |
| WAL | New family **6**, `CANONICAL_ENTRY`, 544 bytes: the current 540-byte ENTRY field sequence plus one big-endian `u32 coverage_tag` immediately after the 64-byte `result_checksum` array and before `result_guard_never_written`; the existing final CRC moves four bytes later and covers the tag. Proposed tag value **1** means the draft's stored-generation canonical header followed by raw payload. | The entry binds store/WAL UUID, LSN/incarnation, file key/index, replay and authority identity, owner triple, writer payload ID, effective length, immutable accepted guard, payload object identity/offset, algorithm and stored checksum. It must not re-label family-3 checksum bytes. Unknown tag or a family/size mismatch closes admission. |
| Payload | New DATA type **3**, `CANONICAL_DATA`, with a 140-byte fixed header: the current 136-byte DATA field sequence plus one big-endian `u32 coverage_tag` immediately before the existing reserved word. The content CRC32C remains a header field; the frame CRC follows content and covers the expanded fixed header. Proposed tag value **1** matches the WAL entry. The object is still padded to 4096 bytes. | Preserve the independent content CRC32C. Treat the stored checksum as **unverified** until a matched canonical WAL generation supplies accepted guard, owner, payload ID and effective length. Family-1/type-1 payload-only values are never treated as canonical. |
| START, non-checksum control and custody | Continue their existing explicit envelope only if the new reader proves each record's floor-6 meaning and cold identity join. | They do not supply the accepted generation's canonical checksum input. Any needed new custody/reader-floor discriminator must be specified before implementation; this table does not assert the old control records are sufficient. |

Family 6 is disjoint from current WAL families 1–4 and the private lock-decision family 5. Payload type 3 is disjoint from current DATA type 1 and file-header type 2. The candidate 544-byte WAL record is below the present `NFSD_FFV2_MAX_WAL_RECORD_SIZE` constant of 4236, but that arithmetic alone is not a capacity or parser qualification. The 140-byte payload header likewise requires all size, alignment and CRC calculations to be requalified. The concrete byte positions, names and numbers should be reviewed before source edits; no old binary is assumed to reject them safely without a test.

The following **candidate byte offsets** are calculated from the existing explicit cursor-write order. Offsets are zero-based, half-open and contain no host-struct padding. The existing WAL entry body ends at 536 and its CRC occupies `[536,540)`; inserting the tag gives the proposed 544 bytes. The existing payload DATA header ends at 136; inserting the tag before its reserved word gives 140 bytes. These calculations are design checks, not encoded test results.

| Candidate record | Field | Byte interval |
| --- | --- | --- |
| WAL CANONICAL_ENTRY | Existing `result_checksum[64]` | `[463,527)` |
| WAL CANONICAL_ENTRY | New `coverage_tag` | `[527,531)` |
| WAL CANONICAL_ENTRY | Existing result guard: `never_written`, `generation`, `writer` | `[531,532)`, `[532,536)`, `[536,540)` |
| WAL CANONICAL_ENTRY | Moved record CRC32C | `[540,544)` |
| Payload CANONICAL_DATA | Existing checksum value, content length, object size | `[56,120)`, `[120,124)`, `[124,132)` |
| Payload CANONICAL_DATA | New `coverage_tag`, existing reserved word | `[132,136)`, `[136,140)` |
| Payload CANONICAL_DATA | Content, then frame CRC32C | `[140,140+content_len)`, `[140+content_len,144+content_len)` |

## Checksum and cold-join rule

For non-NONE algorithms, the request checksum is validated against the request representation **before** accepting a chunk. After assigning its guard, compute the stored checksum from the published Chunks stored representation: accepted guard, complete owner, writer payload ID, effective length, checksum algorithm and registered-length zero value, followed by the exact payload bytes. Persist that value in the paired canonical WAL/result and payload records. A later current-guard or lock-state change does not change this immutable accepted-generation checksum.

On cold read, verify the super/custody/root identities and the WAL and payload record CRCs, then join the payload object to the exact canonical WAL generation and compare all identity, length, algorithm, value and coverage fields. Verify the canonical stored checksum using the WAL's accepted guard and owner **after** that join. Only then can a successful CHUNK_READ use the bytes; compute its response checksum separately over the actually transmitted current guard and payload. `CHECKSUM_ALG_NONE` uses an empty checksum value but still requires the tag, identity join, CRCs and publication checks. A synthetic EMPTY/NOENT chunk has no stored generation and follows the draft's response checksum rule without inventing a payload object.

The existing `ffv2_payload_checksum_valid()` is payload-only and is called by current encode/decode paths. It cannot be reused as a pre-join canonical validator. A future implementation needs separate canonical codec/validation functions and explicit result states so a content-CRC pass is never mistaken for stored-checksum success.

## Ordering and refusal gates

1. Externally exclude old kernels/processes and all open handles from the entire four-file root; start from a newly provisioned empty root. The [two-slot barrier model](ffv2-linux-canonical-two-slot-barrier-model-20261225.md) requires both new-floor super slots durable before the first canonical WAL or payload append. An incomplete or uncertain barrier refuses the writer.
2. For a write, retain the existing WAL/payload publication ordering contract, but do not acknowledge a stable result until the exact canonical payload and accepted-generation WAL join are durable. A partial append, missing counterpart, mismatched coverage tag, floor-4 record inside a floor-6 root, or checksum mismatch holds readmission closed; no fallback to a legacy interpretation or new empty store.
3. Preserve floor-4 roots byte-for-byte outside the new namespace. Conversion of retained bytes, successful LOCK/UNLOCK, repair activation and live runtime remain separate qualifications.

The bootstrap path itself is not specified yet. Current `nfsd_ffv2_store_open()` resolves existing regular `super`, `wal`, `payload` and `custody` children, then recovers their recorded identities; it is not a four-file creator. A separately reviewed provisioner must establish those files, the binding/custody identities and both durable floor-6 super slots before the canonical store can open or append. If the provisioner first creates a lower-floor root and then advances it, the full interrupted two-slot transition table applies, and no lower-floor writer may be admitted during that interval. A direct floor-6 bootstrap still needs both-slot durability and an independently checked cold reader. Neither bootstrap variant is selected or executed by this proposal.

In the inspected cold path, `ffv2_store_recover()` reads super slots, validates the files, claims custody, then replays the body. A floor-6 reader must establish the complete two-slot barrier and matching root/file identities **before** any custody claim or replay side effect. An incomplete or conflicting barrier is a read-only refusal; it must not first alter custody and then report failure. The existing `reader_floor_slots` branch is specific to the earlier readmission floor and does not qualify this new floor.

This is not a complete format approval. It still needs the candidate offsets checked by an independent codec/test, START/control/custody floor compatibility, exact two-slot writer and cold parser behavior, external owner proof, old-reader rejection on disposable copies, and fault-boundary tests for every new record join. It proposes no activation until those are reviewed and demonstrated.
