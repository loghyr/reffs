<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split implementation checkpoint after CHUNK boundary work

Date: 2026-12-24. Bead: `ds-9kfu4`. This advances the earlier
[`13-draft checkpoint`](ffv2-13-draft-implementation-checkpoint-20261224.md)
without rewriting its historical source identity. All 13 local draft
checkouts were read back at the commits in the
[`implementation delta`](ffv2-split-implementation-delta-20261224.md);
each matched and was clean. Reffs is clean at
`569e08fbf7169a62cb03bdb4de351e56141fdf45`. The Linux NFSD
checkout is clean and unchanged during this block at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`.

## Newly bounded Reffs results

| Area | Current result | Evidence |
| --- | --- | --- |
| REPLICATED partial RMW | A present but divergent replica pair is refused rather than selected as a guard source. | [`divergent RMW result`](ffv2-replicated-divergent-rmw-refusal-20261224.md), focused 20/20. |
| CHUNK client reads | Direct, whole-file and repair read allocation use checked count/rounding; whole-file read prechecks the last stripe base. Local byte spans and wire block ranges are checked before dispatch. | [`read rounding`](ffv2-chunk-read-rounding-bounds-result-20261224.md), [`read span`](ffv2-chunk-read-span-result-20261224.md). |
| Ordinary CHUNK client writes | Quotient/remainder count and owner/block ranges are checked; local byte spans are bounded before callback. Caller suites passed. | [`write bounds`](ffv2-chunk-write-bounds-result-20261224.md). |
| Server CHUNK_WRITE | Payload count avoids `uint32_t` ceiling-addition overflow. Ordinary write checks the signed file end and final block before store access; positive short existing-block writes refuse success. | [`server extent`](ffv2-server-chunk-write-extent-result-20261224.md), [`short-write refusal`](ffv2-short-write-refusal-result-20261224.md). |
| Server CHUNK_READ | Incomplete backend payload returns top-level `NFS4ERR_IO`; stored checksum mismatch returns empty per-chunk `NFS4ERR_PAYLOAD_NOT_ATOMIC` rather than successful damaged bytes. | [`read integrity`](ffv2-server-chunk-read-integrity-result-20261224.md). |
| Local PS callback and POSIX allocation | Callback byte spans fit signed file offsets; short existing-block writes refuse success. Initial POSIX allocation loops through partial progress and has a definite zero-progress error. | [`signed span`](ffv2-local-signed-span-result-20261224.md), [`POSIX initial write`](ffv2-posix-initial-write-completion-result-20261224.md). |

These are separate focused runs, not one cumulative full-suite result.
The latest ordinary build and `compose_test` 8/8 passed; the reports
retain each affected suite's counts and logs. The one server fixture
lifetime failure was preserved and corrected before its 76/76 final
run. No live data server, guest, kernel build, or cross-peer test ran
for these patches.

## Remaining gates

1. The Chunks draft still needs precise canonical request and stored
   checksum byte rules. Reffs and Linux NFSD still use payload-only
   checksum inputs; no one-sided migration is justified.
2. Systematic Mojette directions differ from the split draft. Retained
   input inventory and an explicit version or verified migration are
   needed before changing active direction bytes.
3. Ordinary CHUNK_WRITE still writes payload and advances inode size
   before all block records are published; partial bytes and allocation
   or metadata failures have no retained predecessor. The
   [`partial-write boundary`](ffv2-partial-backend-write-recovery-boundary-20261224.md)
   distinguishes immediate refusal from durable rollback. The normal
   POSIX allocation test did not inject short I/O.
4. CHUNK_ROLLBACK and CHUNK_WRITE_REPAIR still have draft result-shape
   and behavior gaps, plus absent retained-generation storage.
   Successful repair and cold-recovery claims remain held.
5. Proxy NFS READ/WRITE/COMMIT/CLOSE still select RS 4+2; the profile
   binding and registration migration are not in place. Trusted
   control negotiation/custody, degraded or loose CHUNK admission,
   successful locks, Delta Writes, operational runtime and promotion
   remain held.

This checkpoint is documentation only. It changes no kernel source,
accepted ref, draft text, or runtime state.
