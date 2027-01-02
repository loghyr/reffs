<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Retained CHUNK payload generations and publication design

Date: 2026-12-24. Bead: `ds-5ofm9`. This is an offline design from the
split Chunks draft `ee0214b7c80b` and Reffs source
`1b4ca7b3fbfb11e7e1f665e43e0e11dc442d76ba`. It extends the
[partial-write boundary](ffv2-partial-backend-write-recovery-boundary-20261224.md).
No disk format or runtime behavior was changed here.

## Source facts that drive the design

- `posix_data_db_alloc()` creates/truncates one
  `sb_<id>/ino_<ino>.dat` file; existing-block writes use `pwrite` on
  that file. CHUNK_WRITE and CHUNK_WRITE_REPAIR write the payload before
  updating `i_size` and each per-block `chunk_store` entry. Exact-count
  checks and the new error mapping reject false success, but do not
  recover prior bytes after a partial or interrupted write.
- `chunk_store` version 3 contains one current `chunk_block_disk` per
  index, with no retained predecessor payload address. `chunk_store_write`
  replaces that entry in memory and marks it dirty. FINALIZE/COMMIT
  persist the metadata file via temp write, `fdatasync`, and rename;
  the inspected path does not sync the parent directory after rename.
- `chunk_store_load()` returns `NULL` on absent, invalid, or incomplete
  metadata. Callers can create or treat a `NULL` store as empty. These
  cases need distinct outcomes before a new format can claim safe cold
  recovery: an unreadable store is not an empty file.
- Current PENDING/FINALIZED rollback marks the block EMPTY; COMMITTED
  rollback is `NOTSUPP`. The draft requires a predecessor COMMITTED
  generation to remain available while a private successor can be
  demoted, subject to its explicit retention scope and custody rules.
- The draft permits **per-block CHUNK_WRITE acceptance** and reports
  each status in `cwr_block_status`. A structurally valid call can
  accept a subset. The publication plan therefore must identify the
  accepted subset and maintain the positional result arrays; it must
  not infer whole-batch success from one payload write.

## Proposed versioned representation

Introduce a new, explicitly versioned chunked-file storage mode. Each
accepted block generation has an immutable payload object, a durable
identity `(store incarnation, file identity, chunk index, generation
ID)`, byte length, owner/cohort and originating authorization context,
guard, checksum representation version, lifecycle state, and a durable
reference to its immediate predecessor where retention is required.
The file identity must distinguish inode reuse, not only an inode
number. A file-level manifest names the current committed generation,
any private PENDING/FINALIZED successor, and retained predecessor per
chunk. It also records the transaction or snapshot sequence and the
committed file length. This representation is a proposed format, not
an assertion that the current V3 store already has these fields.

Use immutable payload objects and a single, checksummed manifest
snapshot as the publication authority. The manifest can describe
several per-block outcomes from one CHUNK_WRITE. A new snapshot becomes
authoritative only after every payload object it references is complete
and durable, and after its own bytes and directory entry are durable.
Keep the prior manifest until the new one has been verified on cold
open. An implementation may use an append-only journal instead, but it
must provide the same ordering, identity, and recovery proof; simply
adding a predecessor pointer to V3 metadata cannot recover overwritten
bytes.

For the first prototype, treating every accepted CHUNK_WRITE as
`FILE_SYNC4` is a conservative policy: stage and sync its accepted
payload objects and owner-to-index associations before reply. It is
stronger than `UNSTABLE4`/`DATA_SYNC4` requests and avoids an initial
unstable-write replay protocol. If later optimized, an unstable path
needs a verifier epoch and a precise loss/replay rule, not just a
shorter `fsync` sequence. The exact request/stored checksum byte rules
are still unresolved in the draft; a new format must carry an explicit
checksum representation version and cannot silently reinterpret V3
payload-only values.

## Publication order and observable states

| Transition | Required ordering | What readers and recovery may select |
| --- | --- | --- |
| CHUNK_WRITE accepted block | Validate authorization, geometry, guard, capacity, and result size. Reserve each accepted slot; stage its new immutable payload; verify exact bytes; sync payload and containing directory. Write a manifest snapshot with private successor plus unchanged committed predecessor, sync it, atomically publish its name/pointer, and sync that directory before success. | Originating, verified authorization may read its private successor; other readers continue to see the predecessor. A rejected slot has no new generation. |
| CHUNK_FINALIZE | Validate owner and selected generation; publish a snapshot marking that successor FINALIZED after its payload and association remain durable. | Predecessor stays globally visible; finalized successor remains private. |
| CHUNK_COMMIT | Validate all selected owners; publish a snapshot switching their selected current pointers to the durable successors and retaining prior generations to the extent required by lock/escrow custody. | Cold readers choose exactly the committed snapshot, never predecessor metadata with successor bytes. |
| CHUNK_ROLLBACK private successor | Publish a snapshot removing the selected PENDING/FINALIZED successor and leaving the prior COMMITTED pointer unchanged. Reclaim its object only after the new snapshot is durable and no other reference exists. | Reader sees the predecessor or EMPTY only if no predecessor existed. |
| CHUNK_ROLLBACK committed repair | Requires an explicit, separately qualified retained-predecessor selection and owner/guard rule from the draft. | Keep this operation `NOTSUPP` until custody, restoration identity, and failure handling are implemented. |

The table proposes an atomic file-manifest snapshot, which is stronger
than the draft's per-block acceptance requirement. The response must
still report each block's outcome. The precise transaction grouping
of FINALIZE/COMMIT across multiple owners should be confirmed against
the split draft's still-open failure-array/cardinality issue
(`ds-bqpbd`) before a wire-visible implementation is declared.

## Failure and cold-open disposition

| Boundary | Safe proposed disposition |
| --- | --- |
| Partial stage write, checksum refusal, or resource failure | No manifest references the incomplete object. Preserve the old committed generation and return the appropriate per-block or top-level error. Garbage-collect the orphan only after a verified inventory shows it is unreachable. |
| Payload sync or directory sync failure | Do not publish a manifest naming that payload. Refuse success; preserve the predecessor and evidence of the failure. |
| Manifest write/sync failure before publication | Prior manifest remains authoritative. Staged payloads are unreachable and may be reclaimed after verified recovery. |
| Rename or directory sync with uncertain result | Treat the operation as indeterminate. On restart, validate both candidate manifest slots/sequence numbers and referenced payloads; choose only a complete authoritative snapshot. Do not infer success from an in-memory dirty bit or a returned error alone. |
| Invalid, missing, or unsupported metadata for a file expected to be chunked | Fence that file and report a recovery-required result. Never create an empty store over unreadable retained metadata or delete it automatically. |
| Metadata says committed but payload missing, short, or wrong checksum | Refuse the affected read and hold recovery; do not synthesize valid zero content. The exact error/status mapping must follow the final checksum and terminal-loss rules. |
| Interrupted cleanup | Retain both reachable generations; cleanup repeats only after a durable manifest proves neither is referenced. |

The proposed manifest validation needs a bounded header/entry count,
file-identity check, format version, exact file lengths, integrity
check, and independent verification of every referenced payload. It
must distinguish no metadata (a genuinely new chunked file) from an
invalid or incomplete existing store. The current V3 metadata load API
does not convey that distinction.

## V3 compatibility gate and focused qualification

Do not auto-upgrade or erase V3. Inventory old metadata and payload
identities first. A V3 file with only a current record and in-place
payload cannot prove a predecessor for an unsettled successor; it
must remain held for an explicit repair or operator disposition. A
verified stable V3 file might be imported into the new format, but
only with a versioned checksum interpretation and a durable source
snapshot. The checksum byte rule and retained-data policy remain
external prerequisites. The on-disk version and feature floor must
reject older readers that would otherwise treat the new store as empty.

Qualify with small private fixture images, not a live DS: independently
inspect payload objects and manifests after each publication boundary,
then cold-open and check exact selected bytes, file length, owner,
guard, status, and retained predecessor. Cover accepted/rejected
multi-block subsets, short writes, allocation and sync failures,
uncertain publication, interrupted cleanup, predecessor retention
under custody, and explicit V3 refusal/import cases. Preserve all
source identities, logs, manifests, receipts, and STOP records for
each stage. Do not promote or enable committed rollback until that
matrix and the authorization/custody contract pass.

No timings, byte budgets, disk measurements, or successful recovery
executions are inferred by this design.

## Later narrow source checkpoints

After this source-pinned design was written, the host implementation gained
a checked metadata load that refuses a present invalid file on cold read,
write, and zero-size SETATTR
([result](ffv2-chunk-cold-open-refusal-result-20261224.md)). Metadata
publication now syncs the containing directories before reporting success
([result](ffv2-chunk-meta-dir-sync-result-20261224.md)); the separate MDS
epoch rename also syncs its directory
([result](ffv2-chunk-epoch-dir-sync-result-20261224.md)). These patches
close the named local API and directory-sync gaps, but leave the proposed
versioned payload/manifest format, retained predecessors, checksum migration,
and atomic multi-object publication unimplemented. The original observations
above describe their stated source baseline.
