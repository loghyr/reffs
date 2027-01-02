<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs PS proxy GETDEVICEINFO reply budget

Date: 2026-12-28. Bead: `ds-68dh0`.

The proxy forwarder now retains an upstream `NFS4ERR_TOOSMALL` and its
`gdir_mincount`. The local server proxy branch checks the complete encoded
success arm against its client's `gdia_maxcount`. An oversized reply returns
`NFS4ERR_TOOSMALL` with the locally required minimum count and only the
protocol error arm. A zero limit returns an empty address body. A fitting
reply retains the upstream layout type and body.

Four synthetic reply tests cover a fitting budget, one byte below the
required size, zero budget, and propagation of an upstream minimum count.
Both TOOSMALL cases verify the eight-byte XDR error arm. The focused
GETDEVICEINFO suite passed **17/17** in ordinary and ASan/UBSan builds,
with leak detection and UBSan halt-on-error enabled. `git diff --check`
and focused source review found no blocker.

The tests exercise reply construction and encoding, not a live forwarded
COMPOUND. The upstream operation-result extraction was reviewed in source.
No live NFS service ran. Logs are retained under
`/home/loghyr/obj/reffs-ps-getdeviceinfo-budget-20261228`.
