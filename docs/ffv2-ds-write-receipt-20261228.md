<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs NFSv3 DS WRITE receipt validation

Date: 2026-12-28. Bead: `ds-z4kv7`.

The Reffs client-side `ds_write()` requests `FILE_SYNC`. It now reports
success only when the NFSv3 WRITE reply is `NFS3_OK`, its returned byte
count exactly equals the requested count, and `committed` is `FILE_SYNC`.
Short or oversized counts and weaker stability promises return `-EIO`,
as do the existing RPC and NFS errors. The decoded reply is freed on
every path.

Four synthetic tests exercise the actual `ds_write()` call through a
stack RPC client. They check the outgoing WRITE procedure, count, data
length, and requested stability, then vary reply count, stability, RPC
status, and NFS status. The focused suite passed **38/38** in ordinary
and ASan/UBSan builds with leak detection and UBSan halt-on-error enabled.
`git diff --check` and focused source review found no blocker.

No network data server was contacted. This fixes a completion check in
the Reffs client/demo I/O wrapper; it does not implement FFv2
PASSTHROUGH multi-copy fanout or MDS repair after an I/O LAYOUTERROR.
Logs are under `/home/loghyr/obj/reffs-ds-write-receipt-20261228`.
