<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs FFv2 nonzero MDS truncate hold

Bead `ds-ex9a8`; source base `b79db6401ce7394e5561eebb5094dcd41c892512`; split Chunks draft `b1cb243d389a98de09e425f8410907d8044e915a`, section `sec-mds-truncate-ec`.

The draft requires the metadata server to translate a logical truncate into per-shard sizes. A stripe-aligned truncate uses layout geometry, and a partial-stripe truncate needs an encoding-aware actor. Current Reffs `nfs4_op_setattr()` sends the same logical size to every data file in its first layout segment. That can be correct for a simple replicated shard size but is not a general FFv2 translation. Until the MDS has the specified geometry and partial-stripe path, a nonzero size request on an inode carrying an FFv2 layout now returns `NFS4ERR_NOTSUPP` before any fan-out. This is a deliberate **prototype limitation**: the implementation does not satisfy the draft's stripe-aligned nonzero truncate procedure yet.

The size-zero path remains on the existing fan-out route. An ordinary direct-handler mock verifies that it starts one DS truncate, while a nonzero FFv2 request returns synchronously with no DS truncate and unchanged MDS-local size/data-block identity. The existing V1 layout fan-out control also passes. `NFS4ERR_NOTSUPP` was added to this implementation's OP_SETATTR status table, matching the draft's unsupported partial-stripe response. The configured ordinary build passed. Fresh selected binaries passed **81/81** `reflected_getattr_test` checks and **7/7** status-table checks, zero failures/errors. `git diff --check` passed. Complete compressed traces are `/home/loghyr/obj/reffs-ffv2-nonzero-truncate-20261229/reflected-v3.log.gz`, SHA-256 `fa938193172d6e658d26c90f562dfabbdd971ec144a2d4b130cefa3b6dfc99da`, and `errors-v3.log.gz`, SHA-256 `49ca0198f51f7253d8af7775d41a8a0ab2c9c69b316078a0042b05b01890e0c8`.

This mock does not prove multi-DS atomicity, restart consistency, actual CHUNK metadata clearing on the DS, or live NFS behavior for size zero. The guard also depends on a present in-memory FFv2 layout; V4 cold admission still needs its separate durable inode binding. No canonical V4 writer or runtime was activated.
