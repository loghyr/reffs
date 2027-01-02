<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Short projection CHUNK_READ EOF check (2026-12-24)

Reffs base: `16e578397270b0aabeeb80561c3bfa15ef732e83`.
Chunks draft: `ee0214b7c80b`, Encoding Chunk Mappings, which says
CHUNK_READ offsets are chunk indices and an expected projection end
alone does not establish payload loss.

`test_chunk_read_short_projection_end_is_not_payload_lost` models a
projection whose final stored block is half the nominal chunk size.
It finalizes that block, reads with a count extending beyond the
high-water mark, and checks one returned chunk, its exact short length
and bytes, its checksum, successful EOF, and no terminal status. A
second read starting at the next chunk index returns an empty
successful EOF. This adds the short-result boundary missing from the
existing empty-store, beyond-high-water, and hole-before-EOF tests.

The complete Reffs build passed. The focused `chunk_read` Check case
passed 8/8, including this new test. Logs are
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/mojette-projection-build-20261224.log`
and `mojette-projection-chunk-read2-20261224.log` in that build
directory. This synthetic data-server fixture does not invoke Mojette
encoding or reconstruct across multiple data servers; it qualifies
only the CHUNK_READ projection-end behavior. No live NFS test ran.
