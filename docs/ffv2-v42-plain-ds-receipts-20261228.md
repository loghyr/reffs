<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 ordinary v4.2 DS receipt helpers

Date: 2026-12-28. Bead: `ds-c4iqo`.

Two one-RPC helpers construct NFSv4.2 SEQUENCE, PUTFH and ordinary
WRITE or READ against a caller-selected DS session, filehandle and
file-info stateid. WRITE requests FILE_SYNC4 and accepts only an exact
count with a FILE_SYNC4 reply. READ accepts at most the requested byte
count and publishes data, count and EOF only after validating the full
reply. Both refuse invalid input bounds, malformed results and operation
errors. They do not select mirrors, retry, or activate the FFv2 plain
demo path.

The synthetic `ec_pipeline_dispatch_test` suite passed 38/38 ordinary
and 38/38 with ASan/UBSan. Controls covered request identity/offset,
exact and short WRITE receipts, weak stability, READ full/short/EOF,
oversized or absent data, invalid EOF, truncated reply, preceding-op
errors, operation and RPC errors, and input bounds. The instrumented
suite used UBSan halt; leak detection was disabled for the existing
full dispatcher fixture. Focused source review found and closed a
preceding-op response check. No network DS or runtime qualification
was used.

These are one-call primitives. They do not settle FFv2 PASSTHROUGH
multi-mirror write completion, partial-write recovery, short-read
continuation, EOF versus refreshed file-size handling, or error-based
mirror selection. The demo gate remains in force. Logs:
`/home/loghyr/obj/reffs-v42-plain-receipt-20261228`.
