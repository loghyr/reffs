<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Private V4 CHUNK_WRITE result-shape fixture

`scripts/chunk_v4_result_model.py` checks a planned WRITE result against a
caller-supplied, already validated V4 snapshot. It keeps a top-level error's
XDR `default: void` arm distinct from an `NFS4_OK` result. Successful
operation results must have one status, activation flag and echoed owner
triple for every requested position, including failures. `cwr_count`
equals the number of status entries equal to `NFS4_OK`, not the length of
the arrays or a successful prefix.

An accepted position must name the selected private generation, or the
selected committed generation when the activation shortcut was reported.
A rejected position cannot name a newly accepted generation or report
activation. The tests cover a mixed three-position result, zero successes,
an empty request, a void top-level error, wrong counts and owners, and
missing or misjoined accepted generations. The fixture's 1,024-entry cap
comes from its experimental manifest model; the split protocol limit is
4,096 positions.

This is an **immediate result-shape check**, not a retained-result codec.
It does not decide how a later lifecycle transition retains an accepted
generation for replay, how to canonicalize the complete request digest,
or how to authenticate a cross-restart requester. It neither writes a
receipt nor joins one durably to a manifest. Production Reffs still uses
the V3 payload-only WRITE path and has no V4 writer enabled.
