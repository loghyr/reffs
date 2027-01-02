<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK write request maxima: host result

Date: 2026-12-24. Bead: `ds-0rnw8`.

The split CHUNK draft defines a 4,096-chunk and 4,194,304-byte request
maximum, and no more than 4,096 checksum entries per operation. The server's
shared CHUNK_WRITE/CHUNK_WRITE_REPAIR payload validator now refuses requests
above those limits with `NFS4ERR_INVAL` before obtaining the chunk store or
mutating file data. The PS write planner refuses oversized payloads or chunk
counts with `-E2BIG` before constructing either write RPC.

Tests exercise an oversized chunk count and payload through both server
operations, assert no chunk store or inode data was published, and exercise
the planner at and above the limits. The three affected test binaries were
rebuilt explicitly. Results:

| Host test binary | Result | Saved log |
| --- | ---: | --- |
| `chunk_test` | 81/81 | `chunk-write-maxima-test-0-20261224.log` |
| `chunk_repair_test` | 31/31 | `chunk-write-maxima-test-1-20261224.log` |
| `ec_pipeline_dispatch_test` | 22/22 | `chunk-write-maxima-test-2-20261224.log` |

Logs are in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`.
An initial invocation ran older test binaries after the top-level ordinary
build; it is not used as validation. A subsequent planner assertion used an
obsolete expected output value after a successful boundary case. Its captured
failure line is preserved in `chunk-write-maxima-planner-assertion-stop-20261224.txt`
in the same build directory. The corrected test was rebuilt and passed.
No kernel or live service test ran.

This change does not implement the separate negotiated session
`ca_maxresponsesize` preflight. It does not change checksum byte definitions,
provide backend rollback on partial write, or activate loose repair.
