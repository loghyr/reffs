<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFV2 EC layout geometry guard (2026-12-24)

Bead: `ds-5tas9`. Parent source:
`ffv2-mirror-encoding-union-20261224` at
`fb4d0de0ab84319ef6be12911fcb1feecf750879`.

The EC pipeline previously checked only that LAYOUTGET supplied **at
least** the caller's `k+m` data-server entries. It did not compare the
layout's encoding discriminator or declared `(k,m)` with the codec that
the caller created. It also flattened the first FFV2 mirror's stripes
while assuming one stripe. A disagreeing layout could therefore reach
device resolution and be read or written under the caller's coding
assumptions.

`mds_layout_get()` now retains the selected mirror's declared encoding,
`k`, `m`, stripe count, and outer mirror count. All EC initial layout
paths check those values and require exactly one mirror, one stripe,
and `k+m` positions before GETDEVICEINFO or DS I/O. The v1 path keeps
its previous minimum mirror-count check. A refreshed layout is held
separately until its shape and ordered device IDs match the existing
session pool; on mismatch the new grant is returned and freed while the
old layout remains available for normal cleanup. Wire LOCK/UNLOCK and
runtime activation are outside this change.

The synthetic proxy READ fixture now includes wrong encoding, wrong
geometry, extra stripe, and extra outer-mirror cases. Each returns
NFS4ERR_INVAL with zero device resolutions, session creations, or
CHUNK_READ calls. Two stale-read cases force a second LAYOUTGET with
changed geometry or a changed device ID. Each refuses the replacement
layout, returns both grants, and avoids I/O on the changed pool. The
original terminal and reconstructable-ordinary-read cases still pass.

Final checks: full Reffs build passed; proxy READ fixture 8/8, EC
dispatch 9/9, EC stripe 11/11, and EC range 13/13 (41/41 selected
tests). `git diff --check` passed. Final logs are retained under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`.

These are offline source and synthetic-test results. They do not claim
live NFS, multi-mirror/stripe support, or a full test-suite pass.
