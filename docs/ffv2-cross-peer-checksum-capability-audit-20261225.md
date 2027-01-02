<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 checksum capability audit (2026-12-25)

Scope: read-only source audit for Bead `ds-d5o28`. Reffs source tip before this
report: `f218aa1ee798fa34d3cc0b7511c08949e28d9e1f`; Linux private StGit
tip: `2aded5e850ced218808ddebcbfe0552f3c726a65`. This is not a runtime or
interoperability result.

| Path | Source observation | Consequence for the split checksum draft |
| --- | --- | --- |
| Reffs MDS layout | `lib/nfs4/server/layout.c` takes the configured superblock algorithm into the segment and publishes it as `ffv2m_checksum_algorithm`, defaulting zero to CRC32. Its static assertions cover NONE through BLAKE3. | Configuration can publish a value broader than the Linux prototype's current response behavior. This audit did not establish which algorithms are configured in any deployment. |
| Reffs client | `lib/nfs4/client/mds_layout.c` checks mirror algorithms with `chunk_checksum_supported`; `lib/nfs4/common/checksum.c` implements NONE, CRC32, CRC32C, Fletcher4, SHA256, SHA512 and BLAKE3. | Local algorithm recognition is broad, but it does not prove a peer can serve that layout or that production operations use the new canonical input bytes. |
| Reffs DS | `lib/nfs4/server/chunk.c` verifies received write checksums and stored read checksums through `chunk_checksum_verify`. | The current production verifier digests payload bytes. The new canonical request/stored representations require a versioned migration before use. |
| Linux private store | `fs/nfsd/ffv2_store.c:nfsd_ffv2_store_checksum_valid` accepts NONE, CRC32, CRC32C, Fletcher4 and SHA256 over content bytes; `nfsd_ffv2_store_write` uses it. | A layout advertising SHA512 or BLAKE3 cannot be assumed writable to this prototype store. |
| Linux prototype read response and NFSD validation | `fs/nfsd/ffv2_prototype.c` emits CRC32 over the returned payload, including the synthetic zero/NOENT path; `fs/nfsd/ffv2.c:nfsd_ffv2_read_chunks_valid` requires CRC32 and checks synthetic zero/NOENT CRC32. | Current read results are CRC32 payload checksums, independent of a broader layout algorithm. They are not canonical stored-generation or response checksums. |
| Linux pure canonical helpers | `fs/nfsd/ffv2_store.c` encodes request/generation bytes and digests NONE through SHA512. BLAKE3 returns `-EOPNOTSUPP`; no production caller uses these helpers. | Passing helper tests and native link does not change production wire or retained-data semantics. |

The presently demonstrable common **production** read-response algorithm is
CRC32, and even that covers payload bytes rather than the Chunks draft's
canonical response representation. This is a capability and representation
gate, not evidence of an observed cross-peer failure. In particular, MDS
layout advertisement, DS request acceptance, stored verification and response
verification must agree on the negotiated algorithm and representation before
any trial. BLAKE3 needs an explicit Linux implementation or explicit
non-advertisement for a Linux DS; SHA512 needs a production-store and response
path. NONE/CRC32C/Fletcher4/SHA256 also require the response-side agreement,
not just store acceptance.

The retained-generation format, old-binary exclusion and cold migration remain
blocked in `ds-8a65b`. CHUNK_READ result shape remains at the author gate
`ds-bqpbd`. No format number, migration, activation or runtime qualification is
selected here.
