# FFv2 split implementation audit: extended work-block checkpoint

Work block began 2026-12-24 17:32 UTC (09:32 Pacific). This checkpoint
was prepared at 2026-12-25 00:25 UTC, **6 h 53 min** into an authorized
up-to-eight-hour block. Bead: `ds-i654r`. The final elapsed time and
Beads count will be added at block end; no account quota or billing
number is inferred from elapsed time.

## Source and specification identities

- Reffs source/doc branch is clean at `885933638e49000f72b8ba701f2da1e63cd9e663`.
  Its latest exact private GitHub backup is branch
  `ffv2-chunk-result-shape-author-packet-20261224` at that same tip.
- Linux NFSD checkout is clean and unchanged at
  `cc7b60d2c5c183bdf4e59e89087d755993b553ab` for this block.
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

At the latest affected source, the configured Reffs build and explicit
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

## Gates and accounting

No live DS, guest, operational NFS, successful lock/repair activation,
accepted-ref promotion or Linux build/test ran in this block. The
system-wide retained-generation, lease custody, Proxy wire migration,
control-purpose and degraded-layout gates described in checkpoint4
remain open. Published draft clarification does not qualify stored
images or cross-peer interoperability.

As of 00:25 UTC, **102 Beads** had `closed_at` within this work block.
This includes read-only audits, focused implementation/tests and
checkpoint tasks; it is not 102 independently qualified features.
The current closeout Bead is still open and not counted. Beads changes
are in the local Dolt server; its `dolt push` is denied to the current
`beads` user, which the operator accepted for now. Reffs commits are
backed up on private GitHub branches with exact readbacks.

`codex doctor --json` reports `overallStatus: ok`, Codex `0.179.0`
on Fedora 45, but no account-usage percentage or billable-cost field.
The goal tool's older token/time snapshot is stale and is not used as
an account quota figure. An hourly account-usage question is pending;
if the UI shows over 90%, this block will stop after its current Bead.
