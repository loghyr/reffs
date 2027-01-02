<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_WRITE partial-result cross-peer audit

Read-only source audit for `ds-bqpbd`. The split Chunks draft is `e597788be5336d9e013981427cf61ff0fec32e61`; Reffs source is `e25f098f7d8992c1de273b67dcf752b131ec84b7`; Linux source is `af551f77546e743d3da0e46ce530cb9913723911`. This note neither changes the draft nor qualifies a runtime.

## Draft facts and unresolved rule

- `sec-chunk-op-bounds` prohibits a data server from *discretionarily* processing fewer lifecycle chunks than requested. It says a capacity rejection is operation-wide and a no-op. The same section requires full-cardinality result arrays even on whole-operation failure, although `CHUNK_WRITE4res` has a `default: void` error arm. Tom has already selected full cardinality only for per-block failures inside `NFS4_OK`; whole-operation errors use their XDR arm.
- The CHUNK_WRITE operation section says the server MAY write fewer requested chunks and the client should reissue the remainder. Its per-block acceptance section instead requires one status per requested block, permits individual refusals, and defines `cwr_count` as the number successfully written. Thus `cwr_count < requested` can result from reported per-block failures **without** a short result array or an unreported suffix. These paragraphs do not specify how a discretionary unprocessed suffix would be represented under full-cardinality arrays.
- The sections also disagree about whether any failed block forces an operation-wide no-op. The per-block section expressly permits accepted blocks alongside failed blocks in an `NFS4_OK` result. The capacity paragraph's no-op promise is narrower if it applies only to rejections made before mutation; it cannot simply override the per-block rule.

**Tom's decision in this session:** Remove the discretionary short-write permission. The server evaluates every requested chunk and returns one status position per chunk in `NFS4_OK`; `cwr_count` counts only successful entries. Per-block failures can therefore make `cwr_count < requested` while all co-indexed arrays remain full length. The client can address failed entries by their original indexes. This decision settles the draft wording but does not change either peer's behavior.

## Implementation snapshot

| Peer | Observed behavior | Limit of conclusion |
| --- | --- | --- |
| Reffs DS, `lib/nfs4/server/chunk.c` | The handler preflights the reply, allocates all `nchunks` result slots, and on its success path fills them with `cwr_count = nchunks`. Its visible gate refusals return a top-level error. The handler does not produce a successful discretionary short count in the inspected path. | The source does not implement the draft's per-block `continue and report` discipline. A late `chunk_store_write` failure returns top-level `DELAY` after data bytes and perhaps earlier metadata have been written; this audit does **not** establish rollback or a no-op for that path. |
| Reffs PS, `lib/nfs4/ps/chunk_io.c` | The caller accepts CHUNK_WRITE success only when `cwr_count == nchunks`, all three arrays have `nchunks` entries, and each block status is `NFS4_OK` with expected owner. CHUNK_WRITE_REPAIR uses the same all-success policy. | This is a strict application policy; it does not support client continuation after a partial per-block success. A future partial-result protocol decision needs a deliberate PS adaptation. |
| Linux NFSD, `fs/nfsd/nfs4proc.c` and `nfs4xdr.c` | The prototype rejects `count != 1`; its CHUNK_WRITE encoder requires `result_count == 1` and emits one status, activation flag, and owner. CHUNK_WRITE_REPAIR is terminal in this tree. | This single-chunk prototype cannot demonstrate multi-chunk response cardinality or partial-result behavior. |

## Suggested draft edit boundaries

1. Retain the selected XDR union and place full-cardinality language explicitly within the `NFS4_OK` arm. State that `cwr_count` counts successful entries among all requested entries; it is not the length of the status arrays.
2. Reconcile the generic no-short/no-op paragraph with CHUNK_WRITE's per-block `continue and report` text. Distinguish a pre-mutation whole-operation capacity refusal from per-block failures after evaluation. Do not promise a no-op for post-mutation failures without a transaction rule.
3. Specify the client's action for mixed `NFS4_OK` results by block status and index. The current Reffs PS all-success policy is narrower than the draft's mixed-result text.

The earlier [geometry/result packet](ffv2-chunk-draft-geometry-result-packet-20261225.md) records Tom's settled CHUNK_READ, void-arm, and nominal-stride choices. No source, build, test, accepted ref, or live service was changed here.
