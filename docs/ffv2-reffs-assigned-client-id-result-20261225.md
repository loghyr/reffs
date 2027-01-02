<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 PS assigned client ID result

Bead `ds-j04rq`. Source commit `c08098bc15dd763a7545e19ffbbea29c7905f285`, read back at the same hash from the private GitHub branch `ffv2-chunk-assigned-client-id-20261225`.

A follow-up comment-only commit `601961457dc6be8eeafb4e2484ffe2a8b99bdf37` removed a stale description of the deleted fallback; it was also read back at the exact hash from that branch. The test results below are from the functional source commit.

The FFv2 CHUNK binding requires the metadata-server-assigned, nonzero `ffv2m_client_id`. The PS no longer derives a fallback from the process ID when the layout supplies a reserved client ID. Direct CHUNK_WRITE, CHUNK_WRITE_REPAIR, CHUNK_FINALIZE, and CHUNK_COMMIT calls return `-EINVAL` before an RPC send for either reserved sentinel. An assigned ID is sent unchanged. CHUNK_READ is unaffected.

The focused dispatch fixture checks all four refusals for both reserved values and checks zero RPC sends. Its positive layout fixtures use assigned IDs. The initial ordinary dispatch run reported four failures because the preexisting synthetic layouts had zero IDs; the fixture correction and that failure log were retained. The final ordinary and ASan/UBSan dispatch runs each passed 30/30. After explicit relink, the ordinary and ASan/UBSan CHUNK server suites each passed 92/92, and the adjacent repair suites each passed 34/34. `git diff --check` passed before commit. Logs are in `/home/loghyr/obj/ffv2-reffs-client-id-20261225/evidence/`.

No live NFS, loose-coupling activation, cross-peer, or canonical checksum qualification is claimed.
