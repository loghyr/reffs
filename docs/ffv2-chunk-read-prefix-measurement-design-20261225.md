<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_READ prefix measurement design

Date: 2026-12-25. Bead `ds-f66t1`. Read-only at Reffs `e6c718dba10f2c637b1eeacfe46b273bae27d293`. The split draft's 4 MiB concatenated response-payload ceiling is distinct from the negotiated session response size. Tom has approved short successful prefixes, including zero when no chunk is ready, and `NFS4ERR_REP_TOO_BIG` for a session `ca_maxresponsesize` overflow. The retained V3 oversized nominal-stride case remains an author decision.

## Exact source boundary

`lib/nfs4/server/chunk.c:nfs4_op_chunk_read()` currently selects `avail` by range and state under `i_attr_mutex`, allocates that whole result, then fills payloads under `i_db_rwlock`. A synthetic hole allocates the retained `cs_chunk_size`; a stored block allocates `cb_chunk_size`. It sets EOF from the returned count and high-water. `dispatch.c` measures the result only **after** construction and can replace an oversized session success with `REP_TOO_BIG`. `chunk_store.c` cold-load checks each actual block size against 4 MiB and the nominal stride, but still accepts a nominal stride above 4 MiB. `chunk.c` WRITE/REPAIR caps aggregate request payload, not nominal stride.

## Bounded selection before payload allocation

1. Preserve the existing trust, file, cold-load and PENDING checks. Under the same metadata lock, determine the in-order `avail` candidates. Keep `avail == 0`'s DELAY/NOENT outcome and count-zero/EOF behavior separate from capacity selection.
2. For a session, make a shallow copy of the COMPOUND result prefix through the current operation, replacing only its current slot with a successful CHUNK_READ containing an empty array. `xdr_sizeof(xdr_COMPOUND4res, trial)` measures the actual tag, prior results, operation header, EOF Boolean and array-length word. Do not mutate the live response or take ownership of preceding result pointers. Reject an invalid/zero measurement before allocating payload buffers.
3. For each candidate in order, form a stack-local `read_chunk4` with its known status and checksum algorithm/value length, a valid pointer to at most 64 dummy checksum bytes when needed, and an empty `cr_chunk`. `xdr_sizeof(xdr_read_chunk4, entry)` measures its exact metadata, including the opaque length word. Add `round_up(payload_len, 4)` separately for the possible payload. Use retained actual size for a stored success and nominal size for a synthetic zero hole; a known status-only error has zero payload. Validate checksum length/algorithm and checked integer sums before addition. Count raw payload bytes, without XDR padding, against 4,194,304 independently. The XDR bound includes padding and preceding COMPOUND results.
4. Stop before the first entry that would cross either limit. If one or more entries fit, allocate and fill only that prefix, preserve their statuses/order, and set EOF from the selected count and high-water. Actual corruption may shrink a predicted full-payload entry to a status-only result, so the preflight is a safe upper bound in that case; healthy entries have an exact measured size. A later PENDING entry remains deferred as before.
5. If the first otherwise valid entry exceeds only the session bound, return top-level `NFS4ERR_REP_TOO_BIG` without a success array or payload allocation. If it exceeds the independent 4 MiB raw-payload ceiling, apply the still-pending retained-nominal policy. Do not encode an empty non-EOF success to hide an unrepresentable first entry. Memory/measurement failure needs its existing DELAY/SERVERFAULT ordering and complete unlock/cleanup paths.

The additivity argument is specific to the current XDR: `CHUNK_READ4resok` is one Boolean plus a variable array of `read_chunk4`; each entry is a fixed sequence of scalars, a bounded checksum opaque, and a payload opaque. `xdr_sizeof` for the empty-array COMPOUND base plus each zero-payload `read_chunk4` plus each padded payload length therefore equals the healthy final XDR length. A host fixture should compare the sum to `xdr_sizeof` of fully populated results at exact and one-byte-over session limits, including a preceding variable-length READ result and a synthetic hole. That comparison is required before treating this accounting as implemented.

## Focused proof and gates

Host controls should check the encoded top-level status and result array for: exact 4 MiB aggregate success; an in-order prefix ending before the next payload; a synthetic hole counted at its full nominal response length; preceding COMPOUND result room; one entry exceeding the session size; PENDING after a fitting prefix; and EOF after a selected prefix. Cold V3 oversized-nominal bytes must remain unchanged under any refusal. The existing PS continuation result is separate evidence, not proof of server sizing.

This design changes no source, XDR, store, build output or runtime. The draft author must still choose the new-write nominal limit and retained V3 oversized-hole status/behavior. No canonical checksum migration or live DS claim follows from this plan.
