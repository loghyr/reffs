<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 CHUNK_READ reply-bound audit

Date: 2026-12-24. Bead: `ds-cf9ca`. Read-only source review at Reffs
`a002dc34ac9c27189ed2f2d9c7ccf3588a2112b9` and split Chunks draft
`ee0214b7c80be9b2d1f8e67e47655c2b3d7fa4cc`. No production source
or draft was changed. No build, host test, service, or client was run.

## Supported findings

1. The draft's `sec-chunk-op-bounds` limits the **concatenated**
   `cr_chunk` bytes in one `CHUNK_READ4resok` to
   `CHUNK_MAX_PAYLOAD_BYTES` (4,194,304). Its CHUNK_READ text permits a
   short result and requires the client to reissue the remainder.
   Reffs `nfs4_op_chunk_read()` checks `cra_count` against
   `CHUNK_MAX_CHUNKS_PER_OP` (`chunk.c:1357-1360`) and counts entries
   (`chunk.c:1442-1455`), then allocates one payload for each hole or
   stored block (`chunk.c:1474-1493`, `1551-1562`). This path contains
   no aggregate payload-byte check or measured compound-response
   preflight. The general dispatch path may replace an oversized
   success with `NFS4ERR_REP_TOO_BIG` **after** the handler builds it
   (`dispatch.c:460-483`); this does not enforce the separate 4 MiB
   aggregate payload rule before allocation. The adjacent WRITE and
   lifecycle handlers do use measured response preflights. The source
   therefore does not establish the draft's CHUNK_READ aggregate bound.
   The earlier [cross-peer audit](ffv2-chunk-read-cross-peer-audit-20261224.md)
   also recorded this gap. It is independent of the still-open checksum-byte
   definition.
2. Cold metadata loading checks magic, version, inode, block count,
   escrow count/size, block state and checksum length
   (`chunk_store.c:750-815`). It copies the stored nominal chunk size
   and checksum algorithm without validating their relationship to
   readable payload geometry (`chunk_store.c:787-790`), and accepts a
   block's actual size without checking it against the nominal stride
   or the operation's payload ceiling (`chunk_store.c:803-820`). The
   read path later uses these sizes for allocation and data access
   (`chunk.c:1482-1497`, `1551-1577`). This is a **cold-record
   validation gap**; the audit does not establish that normal writer
   output reaches an invalid value. It does establish that the loader
   does not reject such values before publication.
3. If allocation of a stored block's read payload fails, the handler
   shortens the success array to the already populated entries
   (`chunk.c:1551-1560`), including a possible zero-length success.
   The draft allows short reads, but progress and retry behavior for a
   zero-entry success before EOF have not been qualified here. This is
   an unresolved operational consequence, not a demonstrated loop.
4. The Reffs PS `ds_chunk_read()` accepts an in-range short result and
   returns its `got` count (`ps/chunk_io.c:657-664`, `798`).
   `ec_chunk_read()` returns that success without reissuing the
   remaining chunk indices (`ps/ec_pipeline.c:679-688`), and its
   encoding callers mark the shard present only when `nread == nblk`
   (`ps/ec_pipeline.c:2202-2208`, `2539-2545`, `3240-3244`). Thus the
   current PS path does not implement the draft's stated client
   continuation after a short read. The effect on a particular layout
   or read has not been measured here.
5. The shared WRITE/REPAIR payload validator requires a nonzero
   nominal `chunk_size` and caps **payload bytes**, but it does not
   separately cap the nominal size (`chunk.c:615-633`). Successful
   writers retain that nominal size as the file stride
   (`chunk.c:1104-1105`, `3209-3210`); a later synthetic hole uses the
   retained stride as its returned payload length
   (`chunk.c:1479-1493`). Therefore the 4 MiB request-payload bound
   alone does not establish that every retained nominal stride fits a
   single CHUNK_READ reply. Whether the draft permits a nominal stride
   greater than its aggregate reply ceiling needs an explicit rule.

## Bounded follow-up

Define an aggregate byte budget and complete compound-response-size
check before publishing CHUNK_READ results. Preserve in-order short
reads with explicit forward progress when a next chunk fits. Decide
the status and handling when one valid chunk cannot fit the reply
budget, while reconciling the draft's failure-array and `TOOSMALL`
wording in `ds-bqpbd`. If short reads remain the selected contract,
make the PS resume a successful prefix at the next chunk rather than
discarding the shard. Define a compatible maximum nominal stride and
validate it on WRITE/REPAIR and cold load; validate actual block size
separately against an explicit retained-format contract before using it
for allocation or I/O. Add focused host controls for the bound, short
result, and cold-load refusal. This audit authorizes no particular
encoding or status choice and makes no runtime-conformance claim.
