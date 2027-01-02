<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK_READ static bounds: host result

Date: 2026-12-24. Bead: `ds-zy3al`.

The data-server CHUNK_READ handler now returns `NFS4ERR_INVAL` for a request
count above `CHUNK_MAX_CHUNKS_PER_OP` before trusted-stateid lookup or store
load. An exact-maximum request against an empty store retains the existing
empty successful response. The explicit zero-count success rule is unchanged.

The PS `ds_chunk_read` carrier refuses a count above that maximum or
`expected_bytes` above `CHUNK_MAX_PAYLOAD_BYTES` with `-E2BIG` before
constructing or sending an RPC. Tests check both client refusals leave
`nread` zero and send no RPC.

After rebuilding the affected binaries, `chunk_test` passes 84/84 and
`ec_pipeline_dispatch_test` passes 23/23. Logs are in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build` with the
`chunk-read-static-bounds-20261224` prefix.

This does not claim that the server caps the aggregate payload of a
successful CHUNK_READ. The split draft's general no-short-processing rule
conflicts with its CHUNK_READ-specific permission for short reads, so the
response policy remains a specification decision (`ds-bqpbd`). No kernel,
guest, or live-service validation ran.
