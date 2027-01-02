<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 CHUNK reply budget and nominal geometry result

Source commit: `4a40bd82247858993ac50e6e65f6cb2d0b10e9db`. The source commit was read back at the exact hash from private GitHub branch `ffv2-chunk-read-budget-20261225`. This is an offline Reffs host result for Bead `ds-pmi4f`; it is not cross-peer or live NFS qualification.

Tom's draft-author decision in this session is: new CHUNK_WRITE and CHUNK_WRITE_REPAIR requests whose nominal stride exceeds 4 MiB return `NFS4ERR_INVAL` before mutation; existing V3 stores retain their exact nominal stride; a legacy synthetic hole that cannot fit the fixed 4 MiB CHUNK_READ payload ceiling returns operation-wide `NFS4ERR_REP_TOO_BIG` through the existing void error arm. A preceding fitting prefix may succeed. This protocol ceiling is distinct from the session response ceiling. The split Chunks draft still needs the corresponding explicit geometry and error-table prose; this patch does not edit it.

The shared WRITE/REPAIR payload validator now checks nominal `chunk_size` as well as supplied payload bytes before trust-table or store work. CHUNK_READ measures the empty successful COMPOUND response including preceding operations when a session exists, then selects an ordered prefix before allocating payloads. Its per-entry XDR size includes checksum metadata and opaque padding; a synthetic hole counts its full zero payload. The aggregate payload cannot exceed 4 MiB, and the selected complete COMPOUND response cannot exceed `ns_maxresponsesize`. A first entry that cannot fit returns `REP_TOO_BIG`; otherwise the successful prefix retains `crr_eof=FALSE` until the high-water mark is reached. A later checksum mismatch can only shrink the measured payload bound.

Focused controls include new oversized-stride refusals in WRITE and REPAIR with no store creation; two 3 MiB synthetic holes split into separate successful READ prefixes; a preceding variable-length READ result under an exact session budget and one byte less; and a preserved oversized nominal stride where a status-only first entry is returned before an unrepresentable hole, which then refuses with `REP_TOO_BIG`. The existing cold-load fixture also accepts a V3 nominal stride above 4 MiB when its actual block is within the payload ceiling, and rejects an actual block above that ceiling. No V3 bytes are resized, reinterpreted or migrated by this patch.

| Configured build | Final result |
| --- | --- |
| Ordinary Reffs, `config.status` SHA-256 `a6795eeec16f5dfb912a80a468de493989450f09ba7e51da667d23f8ef2a60b6` | CHUNK 99/99; REPAIR 35/35 |
| ASan/UBSan Reffs, `config.status` SHA-256 `02119945db1b037a3f5ed2fcd452c67137fec5e6b3c654a17f738c39413591be`, leak detection and halt on sanitizer error | CHUNK 99/99; REPAIR 35/35 |

Both builds explicitly rebuilt `lib/nfs4/server` and relinked `chunk_test` and `chunk_repair_test`. `git diff --check` passed. Final build and test logs are in [the evidence packet](evidence/ffv2-chunk-read-budget-20261225.tar.gz), SHA-256 `ce138e66c182888dcf97a95eec4fbf30cf5d372f22df323c7139cfdbd3725971`; its inner SHA-256 manifest is `8e83b7b8e7cee071b45e165ea41d82831b996b8142f60634ca67521aa6ac8ca7`. Earlier attempts and build logs remain in `/home/loghyr/obj/ffv2-chunk-stride-20261225/`.

Limits: this does not change canonical checksum representation, V3 migration, stable WRITE/REPAIR publication, or draft text. It does not establish an encoded cross-peer result or live service behavior. Reffs and Linux canonical writer activation, successful Linux locks, runtime testing and promotion remain held by their separate gates.
