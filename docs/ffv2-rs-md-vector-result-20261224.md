<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# RS and Linux-md draft-vector result

Source branch `ffv2-rs-md-vectors-20261224` starts from the FFv2 split
audit at `16e578397270b0aabeeb80561c3bfa15ef732e83`. The vector
inputs and expected bytes come from the RS draft at `b8ad882877d3`,
section **RS Interoperability Test Vectors**, tables k=2,m=1 and
k=3,m=2. The Linux-md RAID draft at `4989be838de5`, section
**LINUX_MD_RAID Interoperability Test Vectors**, adopts the k=3,m=2
table.

The new RS assertions passed 11/11 suite tests. The first Linux-md
run failed in the published one-byte case. Its original log remains at
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/md-vector-test-20261224.log`.
The wrapper forwarded small shards to the vendored RAID6 dispatcher.
That dispatcher operates in native or SIMD blocks. The repair uses the
existing RS m=2 implementation for lengths or pointer alignment outside
the RAID6 path's supported shape. It retains the RAID6 path for aligned,
whole-page shards. Both paths are compared in focused tests.

After the repair, the ordinary Linux-md suite passed 17/17 and the
ASan/UBSan Linux-md suite passed 17/17. Their test logs are
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/md-followup-test-ordinary.log`
and `/home/loghyr/obj/reffs-rs-md-vector-asan-20261224/md-followup-test-asan.log`.
The instrumented RS suite passed 11/11. The Linux-md suite covers the
draft parity bytes, short and non-page-aligned encode/decode cases,
aligned page-sized RAID6 output against RS, and unaligned page-sized
fallback output against RS. Existing geometry refusal tests remain in
those suites.

This validates the selected host encoder paths and draft rows. It does
not establish end-to-end client/DS interoperation or every permitted
geometry. The original failure record and generated outputs were
preserved.
