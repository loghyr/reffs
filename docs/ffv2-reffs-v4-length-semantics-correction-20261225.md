<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V4 local length and CHUNK EOF: design correction

Read-only correction for blocked `ds-8a65b`, 2026-12-25. Inputs: split Chunks `e597788be5336d9e013981427cf61ff0fec32e61`, Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`, and the earlier [retained-generation design](ffv2-retained-generation-publication-design-20261224.md). No source, draft, format or runtime changed.

The earlier design proposed a committed file length in the selected manifest. The provisional [V4 manifest](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md) instead has `high_water`, the last-touched chunk bound. These fields have different meanings: trailing EMPTY holes can remain inside `high_water`, and a visible generation can have an effective payload shorter than nominal stride. Current Reffs CHUNK_READ uses `cs_high_water` for per-server EOF and each block's actual size for payload; CHUNK_WRITE advances in-memory `i_size` before FINALIZE/COMMIT.

The split draft's CHUNK_READ section defines `crr_eof` by the data server's last chunk, while its GETATTR-on-data-file section says data-server size is non-authoritative and may diverge from metadata-server size during a write layout. It therefore does **not** by itself require a committed *byte length* field in the V4 manifest for CHUNK_READ. The earlier proposal was a conservative design preference, not a demonstrated protocol requirement. The V4 reader still needs a precise rule for `high_water`, visible/EMPTY rows, short final payloads and rollback so that EOF and synthetic holes are consistent. Local `i_size` persistence and GETATTR reporting need their own checked policy; they cannot be inferred from the manifest's chunk bound.

Decision: do not insert a committed-length field into the provisional 124-byte manifest solely on the strength of the earlier design note. Choose it only if a later source/format review identifies an actual local metadata or recovery obligation. This correction does not remove the independent blockers: full private authorization context, replay/result receipt, checked inode publication, old-owner exclusion, and format/cold-path qualification.
