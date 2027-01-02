<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 RS and Linux-md draft vector audit

Date: 2026-12-24. Bead: `ds-o0b1y`. Read-only source comparison at Reffs
`2a134c3c` against split RS Vandermonde draft `b8ad882877d3` and Linux-md
RAID draft `4989be838de5`.

## Confirmed local correspondence

- `lib/ec/tests/rs_test.c` transcribes all five one-byte `k=2,m=1`
  draft rows and all six `k=3,m=2` rows as fixed expected parity bytes.
  `lib/ec/rs.c` uses systematic data rows, an all-ones P row for
  `m<=2`, and Q coefficients `1,2,4,...` at `m=2`. For `m>=3` it
  constructs the normalized Vandermonde matrix described in the draft.
- `lib/ec/tests/linux_md_test.c` independently transcribes the six
  `k=3,m=2` P/Q rows shared with the RS draft. It also contains local
  round trips and comparisons with the RS encoder. The Linux-md draft
  fixes `m=2` and `2<=k<=253`; the constructor applies those k limits
  and sets `ec_m=2`.
- The configured local `rs_test` completed 11 checks with no failures
  or errors. `linux_md_test` completed 17 checks with no failures or
  errors. Logs are `rs-vector-audit-test-20261224.log` and
  `linux-md-vector-audit-test-20261224.log` under
  `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`.

These observations establish the listed local vector cases and test
results. They do not establish every `k,m`, full-size payload behavior,
independent peer interoperability, or runtime qualification.

## Bound-check follow-up

The RS draft bounds `k+m` at 255 and requires checking parameters before
allocation. `ec_rs_create` rejects nonpositive values and sums `int k+m`
in its upper-bound condition. Large positive `int` arguments can overflow
that sum before the intended bound is enforced. The current invalid-input
test covers `200+200`, not the arithmetic boundary. This is a source-level
validation gap; this audit did not run a large-input probe or infer a
runtime failure.

A separate bounded patch should compare `k` with `255-m` only after
confirming `m` is positive and no greater than 254, then add a focused
invalid-input check. The split encoding bytes and valid geometries should
remain unchanged. No source or runtime state was modified in this audit.
