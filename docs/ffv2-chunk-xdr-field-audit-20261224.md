<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK operation XDR field audit (2026-12-24)

Bead `ds-w67la`. Compared the Chunks draft
`ee0214b7c80b` with integrated Reffs
`86f46c7e3f737e4a461238b79f11083e8f67bd1d`, using the
operation 78–88 argument and result declarations in
`lib/xdr/nfsv42_xdr.x`. This was a read-only declaration audit.
No generated type, handler, test, or runtime state was changed.

| Operation | Top-level argument/result comparison |
| --- | --- |
| 78 COMMIT | Same field order, types, and union arms. |
| 79 ERROR | Same field order and types. |
| 80 FINALIZE | Same field order, types, and union arms. |
| 81 HEADER_READ | Same fields and `CHUNK_HEADER_READ_MAX4=1024` array bounds; draft formatting splits some declarations across lines. |
| 82 LOCK | Same field order, types, and union arms. |
| 83 READ | Same field order, types, and union arms. |
| 84 REPAIRED | Argument identifiers are `cra_*` in the draft and `cpa_*` in Reffs, with the same field order and types. The draft's two-void-arm status union and Reffs' status-only struct encode the same discriminant. |
| 85 ROLLBACK | Argument identifiers are `cra_*` in the draft and `crb_*` in Reffs, with the same field order and types. Reffs' successful result has only `crr_writeverf`; the draft adds `nfsstat4 crr_chunk_status<>` after it. This changes the successful reply's wire shape. |
| 86 UNLOCK | Same argument fields. Its draft two-void-arm status union and Reffs status-only struct encode the same discriminant. |
| 87 WRITE | Same field order, types, and union arms. |
| 88 WRITE_REPAIR | Same argument fields and outer result union. In the successful result, Reffs uses `nfsstat4 cwrr_status<>` where the draft names the same-position array `cwrr_block_status<>`, then the draft adds `chunk_owner4 cwrr_owners<>`. The absent owner array changes the successful reply's wire shape. |

The operation-number assignments 78–88 match. The two structural
differences are visible at Reffs XDR lines 3719–3721 and 3798–3803,
versus draft sections `CHUNK_ROLLBACK` Results and
`CHUNK_WRITE_REPAIR` Results. The corresponding Reffs handlers in
`lib/nfs4/server/chunk.c` populate the current shorter results.
The current `chunk_repair_test` asserts `cwrr_status<>`, so it does not
establish draft-level repair-result ownership. A draft-shaped peer
cannot treat these successful replies as compatible merely because
the opcode and the leading fields match.

These are also behavior gaps. Reffs' `nfs4_op_chunk_rollback()` stops
at the first owner failure and returns it as a top-level status; the
draft defines one co-indexed status per requested owner and keeps the
top-level status successful when each entry could be evaluated.
Reffs' `nfs4_op_chunk_write_repair()` likewise returns a top-level
error on a write failure before constructing a per-chunk result. Its
success path currently allocates only the status array. The draft
requires a co-indexed owner array, including requested triples echoed
for rejected slots. A declaration-only edit cannot satisfy these
result contracts.

The directly used `chunk_owner4`, `chunk_guard4`, `optional_retained4`,
`read_chunk4`, `write_chunk_guard4`, and `checksum4` declarations also
match after whitespace normalization. This comparison does not prove
every transitively nested type, error-status validity, handler
conformance, or peer interoperation. Field identifier spelling alone
does not change XDR bytes. The status-only union/struct equivalence
is specific to their current void arms; adding a non-void arm would
require a new check.

The next design and patches should coordinate XDR and generated-type
edits with per-entry server outcomes, client result parsing, and
focused round-trip and per-chunk tests. `CHUNK_WRITE_REPAIR` owners
must reflect actual accepted identities or echo rejected requests as
the draft directs. Mixed old/new reply handling and rollout need an
explicit choice before any wire exposure.
The separate checksum-byte clarification, repair lock/custody path,
and runtime qualification remain unresolved.
