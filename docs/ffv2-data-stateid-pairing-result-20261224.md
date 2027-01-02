<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 per-file data-stateid pairing: offline result

Bead: `ds-l38ny`. Date: 2026-12-24. Reffs client-only patch; no Linux source or live service changed.

`mds_layout_get` now retains the selected v2 `ffv2fi_stateid` beside its `ffv2fi_fh_vers` in each EC mirror. A v2 entry lacking file info, a nonempty filehandle, or a representable filehandle is refused before device resolution. Trusted v2 CHUNK read/write dispatch uses that paired data stateid and rejects a missing or special token before local or RPC I/O. V1 tight coupling continues to use the common layout stateid; layout management operations continue using it as before. The existing remote trusted-control negotiation hold remains in place. This patch does not enable loose or backend-only CHUNK admission.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

- Full ordinary build: PASS, log `/home/loghyr/obj/reffs-data-token-build-20261224-3.log`.
- Synthetic LAYOUTGET-to-proxy READ fixture: 10/10 PASS, including distinct per-shard data tokens and missing file-info refusal. Log `/home/loghyr/obj/reffs-data-token-proxy-test-20261224-4.log`.
- EC dispatch fixture: 12/12 PASS, including v2 token read/write selection, missing/special token refusal, v1 common-stateid preservation, and the existing loose/null path. Log `/home/loghyr/obj/reffs-data-token-dispatch-test-20261224-5.log`.
- `git diff --check`: PASS before commit.

The initial ordinary rebuild failed because importing a shared stateid header exposed its unrelated RCU include-order dependency. The final code uses a local special-token check matching the shared predicate's all-zero/all-ones `other` rule. The first rebuilt proxy fixture ran 8/10: two new fixture expectations were wrong because the synthetic normal read also reports a layout error and a missing file-info refusal sends LAYOUTRETURN. Both fixture observations were corrected; the final 10/10 and 12/12 results above are from freshly rebuilt test binaries.

Limit: synthetic device and CHUNK transport only. This does not show an MDS issuing distinct registered tokens, negotiated trusted coupling, live NFSD behavior, or a conformant loose/backend-only path. Those remain separately gated.
