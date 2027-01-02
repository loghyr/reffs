<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs FFv2 REPLICATED layout alignment

Date: 2026-12-28. Bead: `ds-utf4n`.

The user selected N mirrors with one stripe and one DS in each mirror for
FFv2 REPLICATED. REPLICATED data I/O remains CHUNK operations with
per-replica integrity. The MDS now emits exactly the declared K replicas,
excluding surplus runway files, with the N+0 protection tuple. Each mirror
retains its own device, stateid, filehandle, writer ID, and checksum tag.

The Reffs client decoder validates every REPLICATED mirror's tuple,
striping, and single-DS shape, then keeps each DS identity. The PS EC
validator accepts K layout mirrors for REPLICATED, while retaining the
one-mirror rule for other encoded layouts and the PASSTHROUGH CHUNK gate.
The offline PS fixture now uses canonical REPLICATED mirrors; existing
range tests continue to exercise the CHUNK path.

Focused MDS wire tests passed **18/18** ordinary and ASan/UBSan; client
decoder tests **11/11** in both builds; PS dispatcher **34/34** and proxy
**22/22** in both builds. MDS and client sanitizer runs used leak detection
and UBSan halt-on-error. PS sanitizer runs used UBSan halt-on-error with
leak detection disabled because the full proxy fixture has known
`mds_layout_error` leaks. The final PS geometry-control edit was retested
at **34/34** in ordinary and instrumented builds. `git diff --check` and
focused source review found no blocker.

These are offline wire and fixture checks, not live CHUNK I/O or runtime
qualification. Logs are under
`/home/loghyr/obj/reffs-replicated-layout-20261228`.
