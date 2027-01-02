<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs repair data-stateid selection

Date: 2026-12-24. Bead: `ds-yosuv`. The split Chunks draft requires
client CHUNK operations to use the selected filehandle/data-stateid
pair. The PS repair path previously passed the common layout stateid
to the DS `CHUNK_WRITE_REPAIR` carrier even for a trusted v2 mirror.

`ec_repair_encoding` now selects that mirror's paired, non-special data
stateid before sending a repair write. A missing or special trusted v2
token is refused before dispatch. The legacy v1 selection still uses
the common layout stateid. The offline fixture checks selection,
missing/special refusal, and the exact stateid copied into a synthetic
CHUNK_WRITE_REPAIR COMPOUND.

The current Reffs DS repair handler explicitly rejects special
stateids, so an anonymous loose v2 repair write cannot succeed in this
implementation. The PS now refuses that path with `-EOPNOTSUPP`
before the DS write instead of sending the wrong common stateid. A
separate admission and authorization change is needed for loose repair.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4` and focused binary build: exit 0
  (`repair-data-token-build2-20261224.log`).
- `ec_pipeline_dispatch_test`: 19/19
  (`lib/nfs4/ps/tests/repair-data-token-dispatch2-20261224.log`).
- `git diff --check`: exit 0.

The first compile attempt failed because the new selector was placed
before the local `struct ec_context` definition. Its log is preserved
as `repair-data-token-build-20261224.log`; moving the function after
the definition resolved that source-order error.

**Limits:** The repair workflow itself was not run. This does not
establish trusted control-session negotiation, repair authorization,
durable repair completion, loose CHUNK admission, or live interoperability.
