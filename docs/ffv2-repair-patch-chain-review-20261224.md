<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 repair transport and store patch review

Date: 2026-12-24. Bead: `ds-p2fj6`. Reviewed the eight Reffs commits
from `00872d2d` through `650f6cb7` against the split Chunks draft at
`ee0214b7c80b`. The working tree was clean; `git diff --check` across
the chain passed. This is a source review, not a new runtime test.

## Confirmed narrow results

The ordinary and repair server write paths now check signed extents,
refuse positive short existing-block writes, and preflight result and
chunk-store capacity before payload mutation. The PS repair carrier
selects a paired trusted v2 data token, checks request geometry, and
inspects full reply counts, status, stability, and owner identity. The
repair success XDR now carries the draft's owner array; its generated
codec and synthetic encode/decode fixture passed. Each commit has its
own focused report and private GitHub readback.

## Actionable gap

`chunk_write_validate_payload()` computes a request chunk count but
does not reject counts above `CHUNK_MAX_CHUNKS_PER_OP` or payload bytes
above `CHUNK_MAX_PAYLOAD_BYTES`. It is shared by CHUNK_WRITE and
CHUNK_WRITE_REPAIR. `ds_chunk_write_plan()` likewise checks arithmetic
but not those protocol maxima before allocating request arrays. The
Chunks draft's bounded-operation section specifies 4,096 chunks and
4,194,304 payload bytes, with server refusal before mutation. This
requires a focused validation patch and boundary fixtures on both
sides; the present review does not claim those bounds are enforced.

## Remaining gates

- The source review did not establish a pre-mutation check against a
  session's negotiated `ca_maxresponsesize` for mandatory reply arrays.
- A real backend may change bytes before returning an error or short
  count. The in-place data block and one current chunk record cannot
  restore a displaced predecessor or make multi-chunk publication
  atomic. No cold recovery was qualified.
- The repair server still returns top-level errors on failed chunks;
  it does not produce the draft's evaluated per-chunk failure slots.
  The new owner array covers the all-accepted success path only.
- Loose v2 repair is explicitly held because the server rejects
  anonymous repair stateids. The trusted control and custody path is
  not qualified. The carrier's older layout-stateid comment also needs
  updating to describe the selected paired data token.

No source or test output changed in this review. No live DS, kernel
runtime, or mixed-peer wire interoperability was exercised.
