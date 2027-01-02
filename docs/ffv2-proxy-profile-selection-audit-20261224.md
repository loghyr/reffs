<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Proxy profile selection after the split encoding drafts

Date: 2026-12-24. Bead: `ds-g0wlf`. Read-only source assessment at
`022d165de7c2d18fde3d6d4b53425b599684482d`. The split-profile
baseline is in `docs/ffv2-split-implementation-matrix-20261224.md`.

## Current selection points

| Caller | Source | Current selection |
| --- | --- | --- |
| Proxy NFS READ | `lib/nfs4/ps/ps_proxy_ops.c`, `ps_proxy_pipeline_read` | Calls `ec_read_encoding_with_file` with `k=4`, `m=2`, RS and 4 KiB shards. |
| First buffered WRITE | Same file, `ps_proxy_pipeline_write` | Sets a fixed `ps_write_buffer_geom` of 4+2 and 4 KiB before marking dirty bytes. The geometry has no encoding field. |
| Inline and COMMIT flush | Same file, `pwb_flush_range_locked` | Derives stripe size as `k*shard_size`; direct read/write calls select RS regardless of the buffer's geometry fields. |
| CLOSE flush | Same file, `ps_proxy_pipeline_close` | Calls whole-file EC write with fixed RS 4+2 and 4 KiB shards. |
| Layout decoder | `lib/nfs4/client/mds_layout.c`, `mds_layout_get` | Decodes the layout's encoding and protection tuple. Pipeline validation compares it with the caller-selected type and geometry before DS resolution. |

The current proxy path therefore does **not** select PASSTHROUGH or
REPLICATED merely because their codec and range functions exist. A
non-RS v2 layout presented to these fixed-RS calls fails the
encoding/geometry comparison before DS resolution. This is a source
conclusion, not a runtime observation. The synthetic profile tests call
the EC range functions directly; they do not traverse proxy NFS READ,
WRITE, COMMIT, or CLOSE.

## Binding needed before widening the proxy

The profile must be known before the first WRITE marks a dirty stripe.
For REPLICATED, a logical stripe is `shard_size`, whereas the present
buffer geometry and dirty bitmap derive `k*shard_size`. Merely changing
the EC dispatch enum at flush would reinterpret buffered byte ranges.
A bounded follow-up should provide one per-file/buffer profile snapshot
containing encoding type, `(k,m)`, shard size, and a layout identity or
epoch suitable for detecting incompatible reissues. READ, inline
flush, COMMIT, and CLOSE must all consume the same selection contract.
Each layout grant still needs to be checked against that snapshot before
DS I/O. How the MDS supplies and renews that authoritative selection
before a buffered WRITE is a design prerequisite; the current proxy
listener config contains only MDS connection/TLS information, not an
encoding policy.

Possible acquisition mechanisms include an MDS profile query at first
WRITE or a separately authenticated per-file profile binding. Those
are **design hypotheses**, not implemented paths or claims that the
drafts already specify such a query. Pending dirty bytes must not be
silently reinterpreted if the binding changes. The recovery/disposition
of an incompatible buffered write needs an explicit contract before
source activation.

Validation needed for any implementation: mismatched layout refusal
before DS sends; stable profile across WRITE/COMMIT/CLOSE; a profile
change while bytes are dirty; PASSTHROUGH `k`-slice and REPLICATED
same-offset replica read/write through the proxy entry points; and
failure/cleanup paths. The synthetic EC tests at the parent commit do
not cover these proxy surfaces.

No source, build, test, kernel, accepted ref, or runtime state changed
in this assessment.
