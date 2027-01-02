<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 REPLICATED read disagreement refusal

Date: 2026-12-28. Bead: `ds-hkkhp`.

The user selected refusal when two individually readable FFv2 REPLICATED
copies contain different bytes; Reffs has no authority to elect a winner.
The two Reffs PS read paths now compare all successful replica payloads
before decoding the affected stripe. A single surviving copy remains
readable. This check is restricted to FFv2 REPLICATED, leaving the legacy
mirror and other encodings unchanged. It does not choose or repair a copy.

The `ps_proxy_terminal_read_test` synthetic fixture exercises both range
and whole-file disagreement. It checks an error return, unchanged first
stripe output and unpublished whole-file `out_len`. Existing controls cover
matching copies and one unavailable copy. The ordinary suite passed 24/24;
the ASan/UBSan suite passed 24/24 with UBSan halt enabled and leak detection
disabled because the existing full proxy fixture has known leaks. `git diff
--check` passed. A read-only focused source review found no blocker.

The fixture mocks successful CHUNK replies; it does not prove wire checksum
verification. A later-stripe error may leave bytes from earlier stripes in
the caller's buffer, while the call returns an error and does not publish a
successful output length. This slice does not change that existing buffer
contract. There was no live I/O or runtime qualification.

The first fixture attempt used thousands of per-byte assertions and stopped
inside the Check result packer. The corrected fixture uses one whole-buffer
comparison. The original failure log and diagnostic trace are preserved.
Logs: `/home/loghyr/obj/reffs-replicated-disagreement-20261228`.
