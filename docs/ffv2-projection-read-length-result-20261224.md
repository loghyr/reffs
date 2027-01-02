<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 projection CHUNK_READ length result

Bead `ds-0khj2`; 2026-12-24. Reffs client-only offline patch. No Mojette direction switch, DS mutation, or runtime test.

The EC caller now supplies each shard's exact expected byte length to `ec_chunk_read`. The remote CHUNK_READ consumer checks a complete response's per-entry length against the nominal full chunks and exact final remainder before it can report all chunks present. An ordinary count-short response remains a short read, so the EC caller can reconstruct from other shards. The local short-circuit path requests exactly the projection bytes and converts a complete byte read to the same chunk-count result as the remote path; a short local read does not mark a shard present. Terminal `PAYLOAD_LOST` propagation is unchanged.

Focused evidence in `/home/loghyr/obj`:

- Ordinary Reffs build: PASS (`reffs-projection-length-build-20261224-final.log`).
- Synthetic proxy READ / layout fixture: 10/10 PASS (`reffs-projection-length-proxy-test-20261224-final.log`).
- EC dispatch and exact one/two-chunk final-length fixture: 13/13 PASS (`reffs-projection-length-dispatch-test-20261224-final.log`). The fixture accepts an exact final short chunk, rejects shorter/longer final payloads despite a complete chunk count, and keeps a count-short response distinct.
- EC range and stripe fixtures: 13/13 and 11/11 PASS (`reffs-projection-length-range-test-20261224-final.log`, `reffs-projection-length-stripe-test-20261224-final.log`).
- `git diff --check`: PASS before commit.

The first rebuilt dispatch run had one fixture expectation for the former local byte-count result. It was corrected to the common chunk-count result; the final 13/13 execution uses the rebuilt binary. All checks are synthetic or ordinary host builds. Retained Mojette direction compatibility, authenticated data-token admission, repair actor authorization, and live behavior remain separate gates.
