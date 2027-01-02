<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 selected data-stateid validation (2026-12-24)

Bead `ds-1im99`. Source base: integrated Reffs
`d025ea5502921ec8a13b2eeb57442d503c77c006`. Core draft:
`1737533d9a50`, sections describing `ffv2ds_file_info` pairing and
coupling. This is a client-side source and synthetic-fixture change;
no data-server, kernel, or runtime work was performed.

After GETDEVICEINFO selects the currently supported single v2 tuple,
the client now validates its paired file-info stateid before creating
a DS session. Loose coupling requires the anonymous all-zero stateid;
trusted coupling requires a non-special data token. A missing or
mismatched pair returns `EINVAL`. The v1 path is unchanged. This
validation neither grants a loose CHUNK session nor negotiates trusted
control; those separate gates remain held.

The first synthetic proxy run exposed an invalid old fixture: its
ordinary loose layouts supplied nonanonymous stateids. That run's
`split-v2-token-proxy-20261224.log` is retained. The fixture now
supplies anonymous stateids for loose layouts and distinct tokens for
its trusted case. Two added cases verify malformed loose and special
trusted tuples stop after the first device lookup with zero DS sessions
and zero reads.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

| Check | Result |
| --- | --- |
| `env PYTHONPATH=/home/loghyr/reply make -j4` | PASS; `split-v2-token-build-20261224.log` |
| `ec_pipeline_dispatch_test` | 14/14 PASS; `split-v2-token-dispatch-20261224.log` |
| `ps_proxy_terminal_read_test` | 13/13 PASS; `split-v2-token-proxy2-20261224.log` |
| `git diff --check` | PASS before commit |

The test helper checks anonymous, nonanonymous, missing, and special
stateids against both coupling models. The proxy fixture covers the
refusal boundary in its synthetic layout-to-read path. No live
GETDEVICEINFO, wire interoperation, or cross-peer trust behavior was
tested.
