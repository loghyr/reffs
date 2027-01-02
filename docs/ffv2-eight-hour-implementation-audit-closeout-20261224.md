<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split implementation audit: extended work-block checkpoint

Work block began 2026-12-24 17:32 UTC (09:32 Pacific). The interim
checkpoint was prepared at 2026-12-25 00:25 UTC, **6 h 53 min** into an
authorized up-to-eight-hour block. Bead: `ds-i654r`. Final accounting is
recorded below; account quota or billing cannot be inferred from elapsed
time.

## Source and specification identities

- Reffs source/doc branch advanced beyond the interim tip
  `885933638e49000f72b8ba701f2da1e63cd9e663` through independent
  checksum vectors, cross-check tests, and source audits. Its final
  closeout commit and exact private backup are recorded below.
- Linux NFSD checkout advanced from
  `cc7b60d2c5c183bdf4e59e89087d755993b553ab` to the clean StGit tip
  `9c74f9843a3dcd1f6ca0c48d0357624fcf714413`, exactly read back
  from private GitLab branch `ffv2-vm-single-repair-20261220`.
- The original [13-draft matrix](ffv2-split-implementation-matrix-20261224.md)
  and [current-tip checkpoint](ffv2-13-draft-implementation-checkpoint4-20261224.md)
  remain historical source-pinned reports. After their audit tips,
  Chunks advanced to `e597788be5336d9e013981427cf61ff0fec32e61`,
  Trusted Stateids to `c8468fa0671a39f54926d755fb174f29781f3cf6`,
  and Requirements to `1817d8852f398b3b9935614b74b13a77f33e067c`.
  Their clean local checkouts were fast-forwarded to those fetched
  published commits. The other ten local draft tips were unchanged.
  Core, Proxy and Delta local tips remain ahead of their remote default
  tips, so no reset or replacement was attempted.
  A final `git status --porcelain` check found all 13 local draft
  worktrees clean; the three updated tips above and the other ten
  historical matrix tips were present.

## Implemented and checked in this block

The accumulated Reffs branch passed an ordinary configured host build
and **455 checks across 20 selected suites** at `6dac8f67`. A separate
Proxy COMMIT fixture build originally failed on an unused test capture;
its log was preserved. A test-only repair passed **11/11** after a
fresh build. Later focused CHUNK work added bounded escrow enumeration,
metadata rename-directory sync, cold invalid-record refusal, writer
stride consistency, and an explicit retained actual-block geometry
check. These are source-specific results, not a claim that the 455
checks were rerun at the latest tip.

At the latest CHUNK-store change in this block, the configured Reffs build and explicit
test relinks passed; CHUNK passed **90/90** and the adjacent repair
suite passed **34/34**. The repair suite first stopped **33/34**
because a direct host fixture had persisted a committed
block with zero nominal stride. Its original failure log was retained,
the fixture was corrected, and the same suite then passed. Exact
commands, log hashes and the narrow limitation are in the
[cold geometry result](ffv2-chunk-cold-actual-size-bound-result-20261224.md).

The [CHUNK_READ audit](ffv2-chunk-read-reply-bound-audit-20261224.md)
identified an unbounded aggregate read payload and PS short-prefix
continuation gap. Its [bounded plan](ffv2-chunk-read-reply-implementation-plan-20261224.md)
does not select a disputed wire status. The first independent cold
metadata-size slice is implemented; the rest of `ds-pmi4f` is blocked
on the CHUNK result-shape decision in `ds-bqpbd` and nominal-stride
compatibility.

The newly published Chunks draft now specifies distinct canonical XDR
inputs for request, stored-generation and response checksums, and the
Trusted Stateids draft clarifies that its zero client-tag rule is
specific to the RFC 8435/v1 binding. The
[new source audit](ffv2-published-checksum-implementation-audit-20261224.md)
shows that Reffs and Linux still use payload-only checksum paths.
The [cutover boundary](ffv2-canonical-checksum-cutover-boundary-20261224.md)
keeps old retained bytes and older readers behind a format-version
proof; no checksum source migration has started. `ds-8a65b` remains
blocked on exact retained-format and old-reader choices.

The pure [canonical encoder](ffv2-canonical-checksum-input-encoder-result-20261224.md)
and [digest helper](ffv2-canonical-checksum-digest-result-20261224.md)
passed focused ordinary and instrumented checks without changing
production callers or retained bytes. The independently generated
[eight-case corpus](ffv2-canonical-checksum-vector-corpus-result-20261224.md)
includes request, stored and response inputs, synthetic NOENT, aligned
Fletcher4 and NONE cases. The focused C corpus cross-check passed
**8/8** ordinary and **8/8** ASan/UBSan after preserving and correcting
an initial fixture-size failure. BLAKE3 lacks an independent reference
in this corpus. The [callsite map](ffv2-canonical-checksum-callsite-metadata-map-20261224.md)
and [Linux retained-provenance audit](ffv2-linux-retained-checksum-provenance-audit-20261224.md)
show why payload-only checksums cannot simply be relabeled as the new
stored representation. The [CHUNK status audit](ffv2-chunk-checksum-result-semantics-audit-20261224.md)
records remaining source/draft differences in checksum failure status,
empty checksum arrays and zero-byte WRITE; it does not choose a new
wire result. `ds-bqpbd` remains a spec-author result-shape gate.

The [dual-guard design](ffv2-linux-dual-guard-read-snapshot-design-20261224.md)
was implemented in the private Linux store/prototype read path. It
captures the visible generation's accepted guard for stored-generation
provenance and the registration's current CAS guard for CHUNK_READ under
one mutex. The pending-successor test now expects the current guard.
The first UML build stopped because `/tmp` was out of quota; its log is
preserved. Retrying with a task-local `TMPDIR` and lower parallelism
passed. A direct fixture-only snapshot call then panicked because that
fixture lacked a reservation object; that call was removed from the
final patch and its failure log preserved. The final UML build and
focused visibility test **1/1** plus adjacent lifecycle suite **203/203**
passed. Exact configuration and log hashes are in the
[Linux result](/home/loghyr/obj/ffv2-dual-guard-20261224/report.md).
`git show --check` and checkpatch passed. No native build or full NFSD
suite was run.

A final source/draft check found that the pure Fletcher4 helper had
accepted a 71-byte canonical input even though the published draft
requires whole words for algorithm 3. The
[alignment correction](ffv2-canonical-fletcher-alignment-correction-20261224.md)
now refuses that input, uses an aligned 72-byte positive vector, and
passes the focused checksum suite **8/8** ordinary and **8/8**
ASan/UBSan. The original vector and failure records remain preserved;
no production checksum caller changed.

## Gates and accounting

No live DS, guest, operational NFS, successful lock/repair activation,
or accepted-ref promotion ran in this block. The offline UML build/test
scope is stated above. The
system-wide retained-generation, lease custody, Proxy wire migration,
control-purpose and degraded-layout gates described in checkpoint4
remain open. Published draft clarification does not qualify stored
images or cross-peer interoperability.

As of 00:25 UTC, **102 Beads** had `closed_at` within this work block.
The final count is recorded below. This includes read-only audits,
focused implementation/tests and checkpoint tasks; it is not a count
of independently qualified features. Beads changes
are in the local Dolt server; its `dolt push` is denied to the current
`beads` user, which the operator accepted for now. Reffs commits are
backed up on private GitHub branches with exact readbacks.

`codex doctor --json` reports `overallStatus: ok`, Codex `0.179.0`
on Fedora 45, but no account-usage percentage or billable-cost field.
The goal tool's older token/time snapshot is stale and is not used as
an account quota figure. An hourly account-usage question is pending;
if the UI shows over 90%, this block will stop after its current Bead.

## Final accounting

The final Reffs **source** change is `71327a01aaea5827a8bdf9bd2130575b66f47aa8`;
later commits only update this report. The Reffs worktree and Linux
kernel worktree were clean at the final source-state check. The Linux
StGit tip and private GitLab readback are both
`9c74f9843a3dcd1f6ca0c48d0357624fcf714413`. The private Reffs
backup branch is `ffv2-eight-hour-audit-closeout-20261224`; its exact
readback after the final report commit is recorded in the final
handoff response. The 13 local draft worktrees were clean, with the
three advanced tips named above.

At 01:20 UTC, the Beads query counted **114** tasks closed since
17:32 UTC, all created by `tom/builder/ffv2-compiler`. Closing
`ds-i654r` adds one; the final count will be verified after closure.
The local Dolt service is reachable at `127.0.0.1:3308` but its push
is denied to the `beads` user. No external Beads backup is claimed.

The local Codex session emits cumulative token counters. Between
17:32:40 and 01:30:32 UTC, their delta was **562,181,735 total tokens**:
561,111,451 input, of which 557,637,922 were cached, and 1,070,284
output. The remaining uncached input delta was 3,473,529. The counter
window omits the first 40 seconds and the last roughly 90 seconds of
the eight-hour block. These counters include cached input tokens;
they are not a bill or an account-quota percentage. The
`codex doctor --json` result was healthy but exposed no quota, cost,
or 90% threshold value. The operator's 66% estimate at block start
was not independently verifiable from the available tools.

Generated builds, test logs, the original failure logs and STOPs for
the final checksum and Linux slices were preserved. The only cleanup
in the final checksum slice removed its task-generated Python bytecode
file and empty directory. This statement does not amend any earlier
resource-cleanup record.

The work block reached its nominal eight-hour endpoint at
2026-12-25 01:32 UTC (17:32–01:32 UTC); final report publication and
Bead closure immediately followed that endpoint.
