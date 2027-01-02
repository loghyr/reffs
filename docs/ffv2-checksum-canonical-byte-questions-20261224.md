<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK checksum canonical-byte questions for the spec author

Date: 2026-12-24. Bead: `ds-emolc`. Read-only against the local Chunks
draft `ee0214b7c80be9b2d1f8e67e47655c2b3d7fa4cc`; no implementation,
draft, build, or runtime change is part of this packet. The author has
already distinguished a client-computable **request checksum** from the
data server's **stored checksum**, which is computed after the server
assigns the new guard. This inventory does not choose either byte stream.

## Fields the current text names

| Source in the Chunks draft | Relevant stated fields | Remaining byte question |
| --- | --- | --- |
| “The chunk header” and `chunk_owner4` | Conceptual guard, owner triple, payload identifier, checksum. The owner is `(co_cohort_id, co_client_id, co_id)`; `co_id` is writer-chosen and need not equal the file index. | There is no single XDR header struct. Define a canonical per-chunk serialization, including the exact owner fields and their order. |
| `CHUNK_WRITE4args` | Batch cohort/client, per-chunk `cwa_co_ids[i]` and `cwa_checksums[i]`, payload ID, offset, nominal chunk size, flags, stability, guard-check union, and packed payload. | Identify exactly which request fields are covered, whether the per-chunk index/actual length is included, and how the one-batch values are repeated or bound per chunk. The expected **prior** guard is optional and is not the guard the server will assign. |
| `CHUNK_WRITE_REPAIR4args` | Cohort/client, per-chunk IDs/checksums, payload ID, offset, nominal size and packed payload; no `write_chunk_guard4` field. | State the repair request's canonical input and how it differs from an ordinary write without introducing an absent guard field. |
| `read_chunk4` | Checksum, effective length, owner, **assigned** guard, payload ID, lock flags, per-chunk status, payload. | Name which of these are in the stored representation and whether the read-time lock/status fields are excluded or frozen at publication. Define the actual stored length and checksum-field zeroing bytes. |
| `checksum4` | Algorithm tag and opaque checksum bytes, with lengths 0, 4, 32 or 64 according to algorithm. | State whether the algorithm tag and XDR length prefix are themselves covered; define padding and byte order for every integer. |

The write wire-framing figure explicitly says `cwa_co_ids<>` lives outside
its per-chunk framing. The conceptual header nonetheless contains the full
owner triple. The figure therefore cannot, by itself, define the stored
header's checksum input. The conceptual-header paragraph also calls the
checksum a 32-bit CRC, whereas `checksum4` registers several algorithms
including SHA-256 and SHA-512. The final rule should make their scopes
consistent.

## Decisions that unblock independent implementations

1. Give a field-by-field, fixed-order byte definition for the request
   checksum and stored checksum, or publish independent canonical byte
   vectors for both. Specify any XDR length prefixes, padding, integer
   endianness, checksum-field zeroing, and actual short-final-chunk length.
2. Say what a server validates when `cwa_checksums` or
   `cwra_checksums` is empty. The current write text permits an empty array
   while requiring the server to compute and persist a checksum. Name the
   selected algorithm and stored input for that case.
3. Define the stored checksum for a synthetic `NOENT` zero chunk, which has
   no persisted generation header. Clarify that its required zero-filled
   payload is an exception to the general “empty for non-OK status” sentence.
4. Define `cr_checksum` on a failed per-chunk read. The draft calls it a
   read-time recomputation, but a `PAYLOAD_NOT_ATOMIC` result has no usable
   payload. Say which value and algorithm the server returns after a stored
   checksum failure, a guard failure, or a separate private content-integrity
   failure. This decision blocks the [Linux read-status correction](ffv2-linux-read-integrity-boundary-20261224.md).
5. Version the retained checksum meaning before changing its bytes. Reffs
   V3 metadata and the Linux prototype store currently retain payload-only
   values; see the [implementation call map](ffv2-checksum-migration-call-map-20261224.md).

These are questions, not proposed answers. The current text and source do
not justify a cross-peer checksum vector or a silent reinterpretation of
existing stored chunks. No successful lock, repair, or runtime claim follows.
