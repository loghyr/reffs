<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_READ reply and PS continuation: bounded follow-up plan

Date: 2026-12-24. Open Beads: `ds-pmi4f` (implementation) and
`ds-bqpbd` (draft result-shape decision). Source snapshot: Reffs
`8c6004bbdc6a56ea1c754bf068c05d73af3d1982`, split Chunks draft
`ee0214b7c80be9b2d1f8e67e47655c2b3d7fa4cc`. This is a
read-only plan. No additional source, build, test, service or client
work was performed for it.

## Contract facts to preserve

- The draft limits concatenated CHUNK_READ payload bytes to 4 MiB and
  currently says a client must resume after a short success. Its generic
  lifecycle paragraph also prohibits short processing for CHUNK_READ;
  the choice is open in `ds-bqpbd`.
- Reffs' read handler currently selects a prefix by count/state, then
  allocates the whole selected result. General COMPOUND dispatch can
  replace an oversized success after construction, but does not
  preflight the read's aggregate payload. The source-pinned details are
  in the [audit](ffv2-chunk-read-reply-bound-audit-20261224.md).
- The PS `ds_chunk_read()` returns the prefix count; its EC caller does
  not reissue a successful short prefix and its encoding consumers
  require the complete requested count before using a shard.
- The first implemented cold-load slice now rejects an impossible
  **actual** block size and an actual size inconsistent with nominal
  stride. It does not cap a nominal stride admitted by the current
  WRITE/REPAIR validator; existing V3 files may carry that value.

## Work after the draft decision

1. Define a server result policy for a prefix that reaches either the
   4 MiB payload ceiling or negotiated COMPOUND response ceiling.
   Preserve result order, per-entry status and EOF meaning. If a
   valid first entry cannot fit, return the operation-wide status
   selected by the draft author; do not publish an empty non-EOF
   success as a substitute for an unrepresentable entry.
2. Select a prefix and check all size arithmetic **before** allocating
   payload buffers. Count synthetic zero-filled holes at their actual
   response length. Count status-only entries with their XDR metadata
   overhead. Account for preceding COMPOUND results and XDR padding
   when proving the complete response fits the session limit. An exact
   XDR measure or a documented conservative upper bound is acceptable;
   a post-construction dispatch refusal is not a preflight.
3. If short success remains legal, make the PS advance by the returned
   positive chunk count and request the remaining suffix. Advance the
   payload, owner and guard output positions consistently; the final
   short physical chunk still uses the correct remaining expected byte
   count. A zero-entry non-EOF success must have an explicit bounded
   outcome, not an unbounded retry.
4. Decide a maximum nominal stride consistent with one-chunk reply
   representability. Treat existing V3 nominal strides above that
   limit as a retained-format compatibility case; do not silently
   replace their metadata, discard the file, or rewrite the stride.
   The current writer's aggregate payload bound alone does not prove
   this property.

## Focused evidence needed

- Server host fixtures for exact aggregate limit, in-order short
  prefix, synthetic hole accounting, prior COMPOUND response room,
  one-entry cannot-fit status, and EOF after a prefix. Each fixture
  must check actual encoded status and result shape, not only helper
  return values.
- PS fixtures for positive short-prefix continuation, final physical
  short chunk, zero-progress refusal, and complete-shard publication.
- Cold-load controls for valid retained nominal geometry and invalid
  metadata refusal, with the original bytes preserved after refusal.
- A configured build and the affected suites after a fresh relink.
  Cross-peer or live qualification remains a separate stage.

The draft author must resolve the contradictory CHUNK_READ short-result
text, operation-wide versus per-entry failure arrays, and capacity
status for an unrepresentable single entry. The exact canonical
checksum byte streams and failed-read checksum value are separate
open inputs. This plan does not choose those wire outcomes.
