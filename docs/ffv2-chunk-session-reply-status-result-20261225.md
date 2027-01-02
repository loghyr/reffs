<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK session reply-size status correction

Source commit: `739584a069b5547afdd197543ba22239ba9f8321`.
Private backup branch: `ffv2-chunk-session-rep-too-big-20261225`, exact ref read back from GitHub.
Bead: `ds-gamh6`.

The user selected `NFS4ERR_REP_TOO_BIG` when a successful CHUNK reply would exceed the session's `ca_maxresponsesize`. The five CHUNK response preflights now return that status. Escrow enumeration treats it as a page-size signal and still searches for a smaller fitting page. The change retains preflight before store mutation and changes no XDR arm or draft text.

Configured ordinary build completed, including recompilation of `chunk.c`; both test executables were explicitly relinked afterward. The relinked `chunk_test` passed 91/91 checks and `chunk_repair_test` passed 34/34 checks. `git diff --check` passed. Evidence is preserved under `/home/loghyr/obj/ffv2-reffs-rep-too-big-20261225/evidence/`; the final test logs are `chunk-test-relinked.log` and `chunk-repair-test-relinked.log`.

Scope limit: this does not implement the still-blocked CHUNK_READ aggregate 4 MiB reply budget or decide handling of a retained oversized nominal stride. No runtime or cross-peer qualification is claimed. The split draft's TOOSMALL wording and error table remain for the spec author to correct.
