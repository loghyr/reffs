<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 current-tip UML store result

Date: 2026-12-25. Bead `ds-b2y88`. Clean private StGit tip
`2aded5e850ced218808ddebcbfe0552f3c726a65` and existing UML
kernel SHA-256
`37209003d7a6dfedc55c1ad4148b6af0e365095d3771065c4c5815f6efc7360f`.
The `.config` SHA-256 is
`3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`.
The current-tip UML build passed in the immediately preceding lifecycle
checkpoint (`ffv2-current-tip-lifecycle-20261225/build.log`); no source
or configuration changed between those two runs.

One offline `nfsd-ffv2-store.*` KUnit run used a new runtime directory,
core dumps disabled, and a 900-second process timeout. It exited zero
and halted normally. KUnit reports **360 pass, 0 fail, 6 skip, 366 total**.
The six skipped cases are one host-custody observation and five private
fixture-media checks (`ffv2_host_head_open_test`, `ffv2_host_media_*`).
No `not ok`, `BUG:`, `WARNING:` or panic line appears in the log.
Raw log SHA-256:
`e9aa046fedebbd7070583961c4fa4b7875119d9df83c37f0619135e158ac0a6d`.

The runtime output and log were preserved; no cleanup occurred. The
observed `/home` free space after the run was 17,337,016,320 bytes,
above the 6 GiB floor. This result covers private UML store fixtures,
not the six host/media cases, live NFSD, canonical checksum migration,
successful lock/repair activation, or promotion.
