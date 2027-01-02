<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Published split checksum rules: implementation audit

Date: 2026-12-24. Bead: `ds-pyir9`. Source tips: Chunks
`e597788be5336d9e013981427cf61ff0fec32e61`, Trusted Stateids
`c8468fa0671a39f54926d755fb174f29781f3cf6`, Requirements
`1817d8852f398b3b9935614b74b13a77f33e067c`, Reffs
`634e8c339cbfed45d5d16136170428481aae5583`, and Linux NFSD
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. All five inspected
worktrees were clean. The three newer draft tips were fetched and
fast-forwarded locally; older local Core, Proxy and Delta tips are
ahead of their remote default tips and were left untouched.

## Newly settled draft contract

The published Chunks change replaces the ambiguous “header plus
payload” phrase with **three distinct canonical inputs**. Each header
is the concatenation of RFC 4506 XDR encodings of its listed fields,
including XDR length words and alignment padding. `checksum4`
preserves the actual algorithm and registered value length while
zeroing only the checksum value bytes. Exactly `effective_len` raw
payload bytes follow the header, without the payload's XDR opaque
length word or padding.

| Input | Canonical header fields, in order |
| --- | --- |
| CHUNK_WRITE request | `write_chunk_guard4` with expected prior guard only if checked; full `chunk_owner4`; payload ID; effective length; zeroed-value `checksum4` |
| CHUNK_WRITE_REPAIR request | `write_chunk_guard4` with `cwg_check=FALSE` and no prior guard; corresponding owner; payload ID; effective length; zeroed-value `checksum4` |
| Stored generation | Guard assigned when that generation was accepted; that generation's full owner; payload ID; effective length; zeroed-value `checksum4` |
| CHUNK_READ response | Transmitted `cr_guard`; `cr_owner`; `cr_payload_id`; `cr_effective_len`; zeroed-value `cr_checksum` |

The data server validates a supplied request checksum **before**
acceptance, then assigns the stored guard and computes a separate
stored checksum. It verifies that stored checksum before constructing
a successful read result, then computes a response checksum using the
fields actually transmitted. Current CAS state in `cr_guard` may
differ from the retained generation's guard. Synthetic `NOENT` holes
use the response representation and zero payload; other per-chunk
error-entry checksum/header fields are not verified data.
`CHECKSUM_ALG_NONE` carries an empty value and performs no checksum
computation or validation. The Trusted Stateids change explicitly
limits its zero client-tag rule to the RFC 8435 flexible-file v1
binding; FFv2's nonzero layout-granted tag remains its own rule.
The Requirements change records these clarifications in the split
regeneration inputs. `tools/check-source.py` passed structure, ASCII
and reference checks for the new Chunks document; its retained log is
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/chunks-e597788-check-source.log`
with SHA-256
`ea8daccce13677907d5361c2e8fc039ff5a68f2e3f1c193bb357da4f46c18094`.
This is not an independent protocol implementation test.

## Current implementation delta

The earlier [call map](ffv2-checksum-migration-call-map-20261224.md)
remains accurate about the old payload-only behavior; its statement
that canonical field bytes were unspecified is now superseded by
Chunks `e597788`.

| Stage | Reffs source | Linux NFSD prototype source |
| --- | --- | --- |
| Request construction and check | PS `chunk_io.c` builds checksums with `chunk_checksum_pack_data()` over payload only. DS `chunk.c:chunk_write_validate_payload()` checks the supplied value against payload only. | `nfs4proc.c` carries request checksum/guard/owner metadata into the prototype request; `ffv2_store.c:nfsd_ffv2_store_checksum_valid()` checks content bytes only. |
| Stored generation | `chunk.c` copies supplied checksum bytes to `chunk_block`; V3 `chunk_store.c` persists those bytes, with no coverage-version tag. A missing checksum array leaves a zero-length stored value rather than computing the layout-selected stored representation. | `ffv2_store.c` carries the request checksum into payload, result and visible records; its separate content CRC32C is also payload-only. The current readmission floor is `NFSD_FFV2_READMIT_FLOOR=4`. |
| Read and synthetic hole | Reffs `chunk.c` checks stored payload bytes against the persisted value and copies that checksum into `cr_checksum`; it hashes only the zero payload for a hole. PS `chunk_io.c` verifies the returned payload only. | `ffv2_prototype.c` verifies visible content/checksum and content CRC32C, then emits a newly computed CRC32 of response payload bytes; its hole follows the same payload-only pattern. |

These source facts show that neither peer implements the new request,
stored-generation and response representations. The newly published
draft did **not** change operation XDR, numbers, statuses or algorithm
registrations. The remaining gap is checksum semantics and retained
data meaning, not a missing XDR declaration.

## Implementation and compatibility gates

1. Implement and independently vector-check canonical serialization
   for all three representations, including checked/unchecked guards,
   repair, short final chunks, synthetic holes and `NONE`. Keep request
   and stored values separate; do not relabel an old payload-only value.
2. Choose a retained-format transition for Reffs V3 and Linux's
   checksum-bearing WAL/payload/result records and readmission floor.
   Old bytes cannot be silently interpreted under the new coverage
   rule. Specify what happens on cold readmission and mixed-version
   peers before writers use the new values.
3. Ensure the stored checksum names one accepted generation and is
   updated atomically with its covered metadata. A current CAS guard
   change must not rewrite the prior generation's checksum merely to
   make a response; a response checksum covers the transmitted guard.
4. Qualify Reffs PS, Reffs DS and Linux NFSD together on private
   fixtures before any interoperability or runtime claim. Keep the
   separate CHUNK result-shape/short-read decision in `ds-bqpbd` and
   retained-generation publication gap explicit.

No checksum source, retained data, Linux kernel, build output or
runtime state was changed for this audit. The new draft bytes unblock
the **design** of a migration; they do not qualify existing stored
checksums or activate repair, locks or live DS use.
