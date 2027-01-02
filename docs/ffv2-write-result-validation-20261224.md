<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# PS CHUNK write result validation

Date: 2026-12-24. Bead: `ds-s95db`.

The ordinary and repair CHUNK write carriers previously returned
success after a top-level `NFS4_OK` without inspecting their per-chunk
result. The split Chunks draft allows short acceptance and per-chunk
failures. The carriers now require the full requested count, complete
co-indexed status arrays, `NFS4_OK` for every requested chunk, and
`FILE_SYNC4` when their requests specify `FILE_SYNC4`. The ordinary
carrier also checks the activation and owner array lengths and that
each returned owner triple matches its requested chunk.

A synthetic COMPOUND response fixture covers full acceptance, short
count, short array, one failed chunk, and weaker stability for both
carriers. The ordinary fixture also covers a wrong returned owner.
The transport is stubbed; no data server is contacted.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused binary build: exit 0
  (`write-result-validation-build2-20261224.log`).
- `ec_pipeline_dispatch_test`: 22/22
  (`write-result-validation-test2-20261224.log`).
- `git diff --check`: exit 0.

**Limits:** A refused short reply may still represent partially
accepted chunks; this change does not retry or roll them back. Reffs'
current CHUNK_WRITE_REPAIR XDR still lacks the draft's returned owner
array, so the repair carrier cannot check that identity yet. These
tests do not establish live interoperability or durable completion.
