# FFv2 Chunks: five-commit implementation delta (2026-12-29)

Read-only source audit for Bead `ds-3teyt`. This compares Chunks draft
`b1cb243d389a98de09e425f8410907d8044e915a` (commits `186824a`,
`d1fefe0`, `37b9783`, `b47394a`, `b1cb243`) with Reffs
`18e750bbc556bc9bc6f3f5b8c1682b746dbaed41`, Linux NFSD
`394a668e3d2ea593969a182c55b999ef6f55a28d`, and Linux client
`c443db1bf48c48dbe5f4fca793f4b6ea0ea4e2e2`.

| Draft rule | Observed source state | Disposition |
| --- | --- | --- |
| Top-level error selects its XDR arm; full per-block arrays are required for an `NFS4_OK` result, including failed blocks. | Reffs `lib/nfs4/ps/chunk_result.c` requires all three WRITE arrays at requested cardinality, counts only `NFS4_OK` entries, and validates `cwr_count`. The Reffs server preflights full WRITE arrays in `lib/nfs4/server/chunk.c:80` and fills them for its successful path. | Reffs happy path and client result parser match this rule. This audit does not establish that every server error path has the required no-mutation behavior. |
| Short CHUNK_READ success can include zero non-EOF entries; the client resumes from the returned count and applies bounded retry to zero progress. | Reffs server `chunk_read_select_prefix()` returns a fitting prefix; `lib/nfs4/ps/ec_pipeline.c:799-845` advances by `got` and bounds zero-progress retries. `lib/nfs4/ps/chunk_io.c:960` refuses premature EOF for a complete shard. Linux NFSD `fs/nfsd/ffv2.c:4271-4284,4503-4518` bounds and accepts a short prefix. | Offline source paths support the rule. These observations are not live-client qualification. |
| If the first otherwise valid READ entry cannot fit the session or protocol payload ceiling, return operation-wide `NFS4ERR_REP_TOO_BIG` with the void arm. | Reffs `chunk_read_select_prefix()` returns `REP_TOO_BIG` for a first non-fitting entry, including an old oversized synthetic hole; `chunk_read_empty_response_preflight()` checks the fixed reply. Linux NFSD uses `nfserr_toosmall` internally for its first-entry probe in `fs/nfsd/ffv2.c:4492-4569`, but `fs/nfsd/nfs4proc.c:4056-4057` translates that status to `nfserr_rep_too_big` on the wire. | No wire-status mismatch established. Linux NFSD's wire conversion matters; citing the provider helper alone would be misleading. |
| New WRITE/REPAIR nominal stride is 1..4 MiB; reject larger stride with `INVAL` before mutation, keep old V3 geometry; an unrepresentable old hole returns `REP_TOO_BIG` rather than resizing it. | Reffs `chunk_write_validate_payload()` checks the nominal stride before chunk-count arithmetic (`lib/nfs4/server/chunk.c:643-661`), and its READ prefix planner uses the stored stride. Linux prototype registration and object binding check chunk size in `fs/nfsd/ffv2_prototype.c:1687-1693` and `fs/nfsd/ffv2.c:4371-4379`; Linux READ validation refuses a hole whose effective length differs from that registered stride. | Reffs has the relevant V3 source paths. Linux's private provider uses a bounded configured geometry; this audit does not prove a migration or older-store compatibility path there. |
| `CHUNK_WRITE` success evaluates every requested chunk, returns three full arrays, and `cwr_count` counts successes rather than a prefix. | Reffs server's current success path sets `cwr_count=nchunks` and populates the co-indexed arrays (`lib/nfs4/server/chunk.c:1330-1370`); its client parser accepts non-prefix success indices and verifies the count. Linux NFSD's current mutation path admits at most one chunk (`fs/nfsd/nfs4proc.c:4304-4310`); it cannot establish multi-chunk semantics. | Reffs success shape agrees; partial per-block failure behavior needs separate design/validation. Linux one-chunk scope is a deliberate prototype limit, not evidence for full batch support. |

The Chunks draft's relevant text is at `draft-haynes-nfsv4-flexfiles-v2-chunks.md:4435-4510,5960-5985,6091-6099,7101-7130`.
No source or draft was modified by this audit. Neither Reffs V4 admission nor Linux wire LOCK/UNLOCK or live runtime is qualified by it.

The next bounded implementation boundary is Reffs' per-block WRITE failure
shape: establish whether a batch can report individual failures without
leaving an operation-wide failure after earlier mutation, then add focused
offline controls for full array cardinality, `cwr_count`, and the published
store state. Do not infer that the current all-success path covers those cases.
