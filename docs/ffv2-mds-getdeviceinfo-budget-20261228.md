<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs MDS GETDEVICEINFO response budget

Date: 2026-12-28. Bead: `ds-ubbl6`.

RFC 8881 Section 18.40.3 makes `gdia_maxcount` a limit on the entire
encoded `GETDEVICEINFO4resok`, including its XDR overhead and notification
bitmap. The native Reffs path previously returned the full body regardless
of that limit. It now computes the success-arm XDR size after selecting the
notification bitmap and before changing the client's subscription. A
positive undersized limit returns `NFS4ERR_TOOSMALL` with that size in
`gdir_mincount`; it leaves the subscription unchanged. A zero limit returns
a valid device ID with an empty address body and still processes the
notification request.

The focused test covers one byte below the exact success-arm size, the
exact fit, zero-limit body and bitmap behavior, and XDR encoding of the
`TOOSMALL` error arm. The ordinary and ASan/UBSan builds and selected
`getdeviceinfo_notify_test` each passed 13/13. `git diff --check` passed.
Focused source review found no blocker. These tests exercise the size
helper and error XDR, not a full native GETDEVICEINFO RPC. The proxy path
forwards the limit upstream and was not changed or tested. No service or
live NFS request ran.

Build and test logs are retained under
`/home/loghyr/obj/reffs-getdeviceinfo-budget-20261228` on loghyr-build.
After the tests, `/home` had 6,907,887,616 free bytes, above the 6 GiB
working floor. The source commit is on a public Reffs feature branch;
review before treating it as released behavior.
