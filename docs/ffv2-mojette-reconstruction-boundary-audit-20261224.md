<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Mojette reconstruction and projection-boundary audit

Date: 2026-12-24. Read-only source/draft comparison at Reffs `a34512bd1025` and Mojette draft `3f818f914f98`, Chunks draft `ee0214b7c80b`. No stored shard, codec, or runtime was changed.

The earlier direction audit (`9e9651573c04:docs/ffv2-mojette-direction-compatibility-audit-20261224.md`) already established the systematic direction mismatch: Reffs uses the last `m` of a `k+m` direction set, while the split draft requires an `m`-direction set. A silent switch would reinterpret retained projection bytes. This report does not reopen that migration decision.

## Reconstruction and boundary facts

| Contract or source | Supported conclusion |
| --- | --- |
| Mojette draft, Directions, Forward Transform, Reconstruction, and Shard Sizes | `W=8`, canonical slope order, `b=row*p+col*q-off`, and `B=abs(p)*(Q-1)+P` for `q=1` define exact per-slot bytes. Systematic data rows and parity projections have distinct sizes; non-systematic slots are all projections. Reconstruction uses available matching projections and their exact bin lengths. |
| Chunks draft, projection chunk layout around line 8740 | A projection of `S_i` bytes has `ceil(S_i/chunk_size)` chunk indices. Its final chunk may be short. A read beyond its end follows ordinary short-read/EOF rules; that alone does not establish `PAYLOAD_LOST`. Expected missing projection bytes instead enter reconstruction/repair. |
| `lib/ec/mojette.h:62-69` and `lib/ec/mojette.c:128-160,294-370` | Core size/bin formula and non-systematic direction generation agree with the draft in this comparison. Systematic slot selection remains the known mismatch. |
| `lib/ec/mojette_encoding.c:97-216,297-374` | Systematic decode checks `total_missing <= m`, then uses available parity projections to recover missing data rows. Non-systematic decode requires at least `k` available projections and selects the first `k`. These are internal Reffs-codec checks; they do not independently prove draft-compatible systematic bytes or every loss pattern. |
| `lib/nfs4/ps/ec_pipeline.c:2240-2305,2880-2920` | Read and repair calculate each expected shard byte size and `nblk=ceil(size/chunk_size)`, then treat `ret==0 && nread==nblk` as a present shard. `lib/nfs4/ps/chunk_io.c:565-610` validates per-entry status, reported effective length against its payload length, checksums, and a maximum `chunk_size`, but its API returns a **chunk count**, not the sum of actual payload lengths or the expected final-chunk length. Thus a complete count alone cannot prove that all expected projection bytes were supplied; the caller's zero-initialized buffer can retain bytes outside shorter returned payloads. This is a source-level completeness gap, not evidence that a particular persisted projection is short or corrupted. |
| `lib/nfs4/ps/ec_pipeline.c:2920-2938` | The repair writer still passes the common `el_stateid` to DS `CHUNK_WRITE_REPAIR`, whereas ordinary v2 CHUNK read/write now use the selected per-file data token. The repair actor's authorization semantics need separate review before changing this call. `CHUNK_REPAIRED` sent to the MDS is a separate operation and is not classified here as a DS data-token call. |

## Existing tests and next gates

`lib/ec/tests/mojette_encoding_test.c` has systematic/no-loss, data-loss, combined-loss, parity-only, and non-systematic round trips, including a larger 24 KiB data-shard geometry. These are same-code encode/decode witnesses, not independent draft vectors. Its size comments use a transposed formula and its buffers are oversized, as documented in the earlier direction audit. `lib/nfs4/ps/tests/ec_pipeline_stripe_test.c` covers finalize block counts for variable-size projections. The tests inspected here do not assert every returned CHUNK payload length against the per-slot expected byte count at the EC boundary.

Bounded next slices: (1) add an explicit actual-byte-count or expected-final-length contract to CHUNK_READ consumption, with synthetic ordinary short final chunk, unexpectedly short expected projection, and EOF witnesses; (2) review the repair actor's exact DS authorization token and carry the selected per-file token if required by the draft; (3) after a retained-data compatibility decision, use independent Mojette vectors for exact directions, per-slot sizes, encoded bytes, and loss-pattern reconstruction. Keep the active systematic codec unchanged until that decision.

Unresolved: no retained systematic Mojette inventory, independent cross-implementation vectors, or live DS behavior was measured here. The draft's broad recovery claim for all allowed loss patterns was not independently proved by this audit.
