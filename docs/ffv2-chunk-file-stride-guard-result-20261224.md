<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK writer stride consistency guard

Date: 2026-12-24. Bead: `ds-5kycd`. The split Chunks draft describes a
file's chunk atomicity unit from its layout geometry. In Reffs,
CHUNK_WRITE and CHUNK_WRITE_REPAIR calculated backend byte offsets from
the request's nominal chunk size, while CHUNK_READ calculated offsets
from `cs_chunk_size` retained on the file. A later request with a
different nominal size could therefore address a different byte span
for the same chunk index. This is a local source-level inconsistency;
no live occurrence was claimed.

Both writer paths now refuse a changed nominal size with
`NFS4ERR_INVAL` immediately after loading the file's store, before
reservation, payload write, or block metadata update. An empty store
whose retained size is zero can still establish its size on the first
valid write. The guard does not change the stored format, re-stripe a
file, or interpret a new layout generation.
“Both” here means the CHUNK_WRITE and CHUNK_WRITE_REPAIR **data-server
handlers**. The PS local short-circuit in `ec_chunk_write()` writes a local
data block without those handlers; its own layout/geometry contract is a
separate path and is not qualified by this guard.
The draft's operation-error table currently omits `NFS4ERR_INVAL` for
CHUNK_WRITE and CHUNK_WRITE_REPAIR despite using it in their validation
rules; that [spec-author discrepancy](ffv2-chunk-result-shape-author-packet-20261224.md)
still needs reconciliation before a conformance claim.

Both writers previously set `cs_chunk_size` and the per-file checksum
algorithm before the backend accepted a first payload. Those assignments
now occur only after a complete backend write, so an initial allocation
failure does not pin an otherwise empty file to a rejected request's
geometry or checksum policy. The existing five-status allocation-error
fixtures were made checksummed and now assert that both fields and the
store dirty bit remain unset on each refusal.

Two isolated fixtures first write a full chunk, then submit a request
with a different nominal size through the same ordinary or repair
writer. They check refusal, unchanged retained size and block record,
unchanged inode length, and the original data bytes in the backend.
The ordinary writer fixture also persists and reloads its first block
record before the second request, so its guard witness covers the cold
metadata-load path. This is a synthetic persisted PENDING record, not a
crash-recovery claim.
After a top-level library rebuild and explicit fixture relink,
`chunk_test` passed **90/90** and `chunk_repair_test` passed **34/34**;
the ordinary build passed. Build and per-suite logs are retained under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` with the
`chunk-file-stride-` prefix. The final passing run uses the
`chunk-file-stride-policy-` names after the policy-order correction;
the earlier passing pre-correction logs are preserved. `git diff --check`
passed.

The added cold-load assertion was then compiled and run against the same
library: `chunk_test` remained **90/90**. Its separate logs are
`chunk-file-stride-cold-{build,test}-20261224.log`.

These are host fixtures, not a process-restart proof of
geometry or a mixed-peer test. The authorization/custody, retained
generation, checksum-byte, successful repair and runtime gates remain.
An older empty V3 store could already contain a policy field set by a
failed write under the previous ordering; this patch does not rewrite or
silently clear such retained metadata. A retained-store inventory would
be needed before claiming an automatic migration policy.
