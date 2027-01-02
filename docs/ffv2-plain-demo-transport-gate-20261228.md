<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 plain demo transport gate

Date: 2026-12-28. Bead: `ds-gyjpq`.

Reffs' FFv2 GETDEVICEINFO decoder accepts NFSv4.2, while the legacy
`plain_read` and `plain_write` helpers in the demo use NFSv3 DS RPCs and
only mirror zero. They now return `-EOPNOTSUPP` for FFv2 before opening
the file, requesting a layout, or contacting a DS. FFv1 behavior is
unchanged by this branch. The separate FFv2 EC PASSTHROUGH CHUNK gate
continues to refuse that incompatible path.

The focused `ec_pipeline_dispatch_test` suite passed 35/35 ordinary and
35/35 with ASan/UBSan; its new test calls both helpers with NULL session
and path to prove the early refusal and unchanged output. Instrumented
tests used UBSan halt and leak detection disabled for the existing full
dispatcher fixture. `git diff --check` passed. No live I/O was run.

This gate does not implement FFv2 PASSTHROUGH I/O. The follow-up needs
ordinary NFSv4.2 READ/WRITE/COMMIT over each layout mirror, per-copy
stateid and credential handling, write completion rules, and the read
failover and file-size refresh policy chosen by the user. The legacy
demo helpers are not a production proxy I/O path.

Logs: `/home/loghyr/obj/reffs-v2-plain-transport-gate-20261228`.
