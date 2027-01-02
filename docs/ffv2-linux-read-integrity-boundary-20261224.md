<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux NFSD CHUNK_READ integrity-status boundary

Source-only assessment on 2026-12-24. Linux baseline:
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`; Chunks draft:
`ee0214b7c80b`. No Linux source, build, test, or runtime state changed.

## Established mismatch

The Chunks draft describes a persisted checksum or guard failure as an
`ERRORED` generation and says CHUNK_READ reports a per-chunk
`NFS4ERR_PAYLOAD_NOT_ATOMIC`. Reffs `lib/nfs4/server/chunk.c` does so for a
stored-checksum mismatch, retaining the recorded checksum and omitting the
damaged payload. The Linux prototype in `fs/nfsd/ffv2_prototype.c`
currently frees the entire read result and returns operation-level
`NFS4ERR_IO` when either its stored checksum or private content CRC32C fails.
Its existing `ffv2_proto_checksum_test` expects that operation-level error.
The generic Linux provider/result path already admits a per-chunk
`PAYLOAD_NOT_ATOMIC` status with zero effective length. This comparison is
between two data-server implementations; it does not demonstrate a live
interoperability failure.

## Wire-value decision needed before patching

The draft defines `cr_checksum` as a checksum recomputed over the stored
header and chunk at read time, but also says `cr_chunk` is empty for a
non-OK status. It separately says a `PAYLOAD_NOT_ATOMIC` chunk's content is
undefined. The draft's synthetic `NOENT` hole is an explicit exception to
the empty-payload sentence. Exact canonical checksum bytes for the new
request/stored split are still being specified.

The Linux prototype can accept several checksum algorithms in its private
store, but its read-result validator currently accepts only CRC32 with a
four-byte value. A failed private CRC32C check may occur even when the
recorded client checksum validates. For an error element with no payload,
the current texts do not establish whether the reply should carry the
recorded checksum, a checksum recomputed from the now-damaged bytes, or
another defined value. Choosing one silently would create a new wire rule.

The bounded follow-up should first define the checksum field for a failed
per-chunk read, including the two different integrity checks and the
algorithm accepted on the wire. Then it can change only the checksum-failure
path, preserve owner/guard/payload identity and omit damaged bytes, and test
a damaged chunk beside an independently healthy chunk. Actual payload I/O
failures remain a separate status decision. This does not gate source-only
auditing elsewhere, and it does not enable locks, repair, or runtime.
