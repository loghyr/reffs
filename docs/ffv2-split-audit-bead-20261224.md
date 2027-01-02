<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 13-draft implementation audit

Audit the current 13-document FFv2 split against the Reffs and Linux NFSD
implementation tips. This is an audit task. It does not authorize runtime
activation, source promotion, or protocol feature advertisement.

## Inputs and baselines

- Split rationale: `/home/loghyr/Documents/ietf/ffv2-split.txt`.
- Draft checkout tips: the exact 13 Git identities listed in
  `docs/ffv2-split-implementation-delta-20261224.md`.
- Reffs: `ffv2-spec-split-sync-20261224` at `34003d0a72ea9aab5e336404eb033687bd90c331`.
- Linux: `ffv2-vm-single-repair-20261220` at
  `cc7b60d2c5c183bdf4e59e89087d755993b553ab`.

## Acceptance

1. Inventory every draft and its change history, with normative surfaces
   relevant to Reffs, Linux NFSD, or both.
2. Compare current XDR declarations and key semantics to source, naming
   exact implemented, held, absent, and ambiguous paths. Do not equate a
   named constant with an enabled feature.
3. Identify any cross-draft contradiction or missing byte rule that blocks
   a safe implementation, and record the author's known resolutions.
4. Give each independent implementation follow-up a bounded scope,
   prerequisite, source baseline, and validation target in the audit. File
   only actionable follow-up issues; do not claim them as part of this audit.
5. Preserve the current source branches, build evidence, retained stores,
   and STOP records. Publish the audit report on a private backup branch.
