<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# PS CHUNK_WRITE_REPAIR request plan

Date: 2026-12-24. Bead: `ds-lpmrb`.

The PS repair carrier now uses the same checked chunk-count and owner
plan as ordinary CHUNK_WRITE before building a COMPOUND. This refuses
zero chunk size or payload length, final block-index overflow, and
owner-ID sequence overflow. It also avoids the previous uint32_t
`data_len + chunk_size - 1` addition when counting a partial tail.

The focused synthetic carrier fixture verifies those refusals occur
without an RPC and that a valid nine-byte payload at eight-byte chunk
size emits two owner entries. Its transport stub records the request
and returns `-EIO`; no data server is contacted.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused binary build: exit 0
  (`repair-write-plan-build-20261224.log`).
- `ec_pipeline_dispatch_test`: 20/20
  (`repair-write-plan-test-20261224.log`).
- `git diff --check`: exit 0.

**Limit:** This validates carrier arithmetic, not actual repair
authorization, checksum migration, durable completion, or live DS I/O.
