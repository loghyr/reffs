<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK_WRITE_REPAIR success owner result

Date: 2026-12-24. Bead: `ds-89dd9`. The split Chunks draft's
successful repair result names `cwrr_block_status<>` and then
`cwrr_owners<>`. Reffs previously sent only its shorter
`cwrr_status<>` array. The XDR now has the draft's field order and
names. The generated types and codec were rebuilt from that source.

The DS reserves both arrays before payload mutation. After each
accepted chunk record, it fills the corresponding owner with the
requested `(cohort, client, co_id)` triple. The PS carrier requires
complete arrays and exact owner identities before reporting success.
The server fixture checks single and multiple owners and performs an
XDR encode/decode round trip; the synthetic PS response fixture also
checks wrong-owner refusal.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- `env PYTHONPATH=/home/loghyr/reply make -j4`: exit 0, including
  regenerated XDR (`repair-owner-result-build-20261224.log`).
- `chunk_repair_test`: 30/30
  (`lib/nfs4/tests/repair-owner-result-server-test2-20261224.log`).
- `ec_pipeline_dispatch_test`: 22/22
  (`lib/nfs4/ps/tests/repair-owner-result-client-test-20261224.log`).
- `git diff --check`: exit 0.

**Limits:** This is a prototype wire cutover with no mixed old/new
peer compatibility established. The DS still returns top-level errors
for failed chunks instead of the draft's evaluated per-chunk failure
slots. It does not provide rollback of partially accepted bytes,
durable repair, or live interoperability. No live DS or kernel runtime
was exercised.
