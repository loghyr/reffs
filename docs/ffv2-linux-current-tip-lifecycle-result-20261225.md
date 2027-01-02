<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Linux FFv2 current-tip UML lifecycle result

Date: 2026-12-25. Bead `ds-r86fy`. The private Linux StGit source tree
was clean at `2aded5e850ced218808ddebcbfe0552f3c726a65` before and
after testing. The existing UML output slot was
`/home/loghyr/obj/ffv2-dual-guard-20261224/uml`, with `.config`
SHA-256 `3ca5b9c66d2261775755dd5990cdedde6c65cf01b3caaa881dccfeb368e7669b`.
`TMPDIR` and new logs were placed under this report directory. The
current-tip `make O=... ARCH=um -j4 linux` passed; build log SHA-256
`8db969365f5d233d0ecee7610d5d645352e32f092dbc01808d9282684a4a46f0`.

The first `nfsd_ffv2_lifecycle.*` KUnit attempt used a 180-second
process timeout. It exited **124** at case 103 without a KUnit final
total. Its log SHA-256 is
`0a1790700fe1f1c13e2fecc9d4bb6e859355351155f23762ae184ce0a8be0743`.
After the last passing case it recorded UML/lock-trace warnings during
termination. That attempt is an incomplete timeout, not a 203-case
pass or evidence that the production source failed a selected test.
No first-attempt UML process remained before the next run.

One fresh attempt used a separate `uml-runtime-extended` directory,
core dumps disabled, and a 900-second process timeout. It exited zero
with KUnit `pass:203 fail:0 skip:0 total:203`, then halted normally.
The completed log SHA-256 is
`b54f385d41b6c3b6ea3882038f20d001d9fb3431a061db7b823e075c0f5c86ed`.
It contains no `not ok`, `BUG:`, `WARNING:` or panic line. Both raw logs
and their runtime directories were preserved. Observed `/home` free
space after the run was 17,338,175,488 bytes, above the 6 GiB floor;
no cleanup occurred.

This is offline UML KUnit coverage of the current private source tip.
It does not qualify a live NFSD service, cross-peer checksum semantics,
format migration, successful locks/repair, or source promotion.
