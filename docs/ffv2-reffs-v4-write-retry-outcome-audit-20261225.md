<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V4 WRITE retry and outcome identity

Read-only source audit for blocked `ds-8a65b`, 2026-12-25. Source pin: Reffs `e25f098f7d8992c1de273b67dcf752b131ec84b7`; Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This narrows the result/replay gap in the [V4 proposal](ffv2-reffs-v4-empty-store-layout-proposal-20261225.md). No source, format, build, test or runtime changed.

## Inspected source behavior

In `lib/nfs4/server/chunk.c`, the PENDING contention loop lets a request through when the stored PENDING block has the same `(cohort_id, owner_id, client_id)` as the presented block. The adjacent comment calls that an “idempotent retry.” The later write path still writes payload bytes and constructs a replacement PENDING block with `cb_gen_id = old_blk->cb_gen_id + 1` when an old block exists. Thus the observed same-owner gate is **permission to proceed**, not a proof that the operation returns the original result without mutation. With a guard check, a repeated request may instead meet the current-guard refusal; that also is not an exact replay of its prior result. This is a source-path observation, not a measured duplicate-RPC incident.

Live NFS session slot caching can affect whether a retransmission reaches this handler. The inspected sessions set `ns_flags = 0` (“no persistent sessions or RDMA”), and their saved replies are memory-owned. The proposed V4 `CURRENT` selector names bytes, not the request that selected them. After an uncertain reply or restart, those facts alone cannot determine whether a later request is a replay, a distinct transaction with matching owner fields, or a request to be reconciled against the selected generation.

## Format and publication obligation

A future canonical writer needs a durable result identity linked to the exact selected manifest state. At minimum its design must distinguish the file incarnation, validated origin, request identity and digest, each requested chunk's position, accepted/refused outcome, assigned guard, stability/verifier and the selected manifest identity. A same-key/different-request collision must refuse rather than silently reuse a result. For `NFS4_OK`, the receipt must preserve the draft-author-selected full-cardinality per-block results while `cwr_count` counts successes; a top-level error uses its XDR error arm. The candidate identity key and encoding remain unassigned. NFS session slot/sequence may be useful while that session lives, but a cross-restart reconciliation rule must also address a client using a new session.

The publication rule must make the result receipt and selected accepted-generation snapshot recoverably inseparable. A receipt without its selected object or a selected manifest without enough outcome information cannot justify an exact replay claim. An interrupted publication may leave a prior or new selected snapshot; cold recovery must verify which one and hold an ambiguous outcome closed. Replaying a matching request must not stage a second object or advance the guard merely because the owner triple matches. The initial V4 byte tables have no receipt record, so they remain incomplete for this claim.

This note proposes no immediate V3 retry change: its in-place payload and native metadata have separate durability gaps. A later offline qualification needs independent receipt/manifest bytes, mixed per-block outcomes, uncertain publication boundaries and cold restoration evidence before a canonical writer can claim stable replay behavior.
