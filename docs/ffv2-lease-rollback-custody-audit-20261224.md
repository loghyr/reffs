<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Lease-driven CHUNK rollback: completion boundary

Date: 2026-12-24. Bead: `ds-p0dyl`. Read-only source assessment of Reffs
`f9c87406984ff9e0399a67007df07862ddd8b66d`; no source, fixture,
stored data, or runtime state changed for this assessment.

## Observed path

`nfs4_client_expire()` calls `chunk_rollback_for_client()` before removing
the client's incarnation record, but ignores the sweep's return value and
continues with retirement and session/stateid teardown. The sweep returns
only a `uint32_t` count of in-memory transitions. Its collector visits
inodes with an already attached `i_chunk_store`; it does not load stores
from disk. Initial allocation, bounded grow, or collection failure returns
zero, indistinguishable from a complete scan that found no work.

For each collected inode, `chunk_store_rollback_for_client()` changes
PENDING/FINALIZED entries to EMPTY, keeps COMMITTED entries, and transfers
adopted lock custody back to MDS escrow. It marks the in-memory store dirty.
The outer sweep adds those transitions to its total before calling
`chunk_store_persist()`. It ignores that call's return value and later logs
the total as rolled back. The current persistence helper leaves `cs_dirty`
set on failure, but the expiry caller has no completion or retry disposition.
If `state_dir` is NULL, the sweep deliberately skips persistence.

The collector comment calls a missed sweep benign because a dead writer
cannot issue new writes. That does not establish durable cleanup of its
already PENDING/FINALIZED entries: the same expiry comment says those entries
can otherwise remain pending. A store present only on disk is outside this
collector's current scope. These are source-level coverage and accounting
gaps; this assessment did not demonstrate a particular cold-restart outcome.

## Contract needed before a completion claim

1. Return a typed sweep result that distinguishes no work, complete
   durable discharge, partial discharge, and failed/unknown scan. Count
   changed in-memory entries separately from durably persisted entries.
2. Define the authoritative inode/store universe, including cold persisted
   stores, and a resumable cursor or durable work record. Allocation and
   bounded-scan refusal must remain visible to the expiry decision.
3. Define what fences the old writer's work and any transferred lock custody
   while some inode is not durably discharged. Retain or record that custody
   before treating client-incarnation removal as final. A persistence error
   after rename may mean either version is visible, so recovery must inspect
   and reconcile rather than infer the old file survived.
4. Validate independent multi-inode, cold-store, incomplete-scan, and
   persistence-failure outcomes on isolated storage. Require a cold-open
   receipt that identifies each discharged owner/escrow state. These are
   future validation targets, not tests run here.

The recent metadata directory-sync change improves one persist boundary;
it does not make this server-wide sweep complete or its ignored error
observable. Successful locks, repair activation, live runtime, and promotion
remain separate gates.
