# Terminal CHUNK_READ status: source candidate (2026-12-24)

Source base: Reffs `16e578397270b0aabeeb80561c3bfa15ef732e83`.
Specification: Chunks draft `ee0214b7c80b`, sections
`NFS4ERR_PAYLOAD_LOST` and `CHUNK_READ`.

An explicit `NFS4ERR_PAYLOAD_LOST` from the CHUNK_READ compound,
operation, or chunk entry now has a private pipeline result distinct
from ordinary `-EIO`. The EC stripe, whole-file read, and repair walks
stop before decoding or reporting an ordinary shard error when they
receive that result. The proxy NFS READ, WRITE, and COMMIT boundaries
translate it to the protocol status; other errno results retain their
previous mapping. The server's operation-status table admits that
status at these boundaries. A failed shard that does *not* explicitly
report terminal loss is not promoted to terminal loss.

This change propagates a terminal declaration it receives. It does
not implement durable damaged-range state, a data-server tombstone,
the repair actor, or a client-side POSIX errno mapping. It does not
claim full FFv2 read or repair conformance.

## Validation and limits

- Full Reffs build: PASS, log
  `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/terminal-payload-build3-20261224.log`.
- `ec_pipeline_dispatch_test`: 9/9 PASS. The cases cover chunk-entry,
  operation, and compound terminal statuses; one stripe aborts before
  parity can hide terminal loss; the proxy status mapping distinguishes
  terminal loss from ordinary `-EIO`. Log:
  `terminal-payload-dispatch6-20261224.log` in the same build directory.
- `ps_proxy_creds_forward_test`: 23/23 PASS, log
  `terminal-payload-creds-20261224.log`.
- `ps_proxy_pipeline_commit_test`: 11/11 PASS after compiling that test
  with `-Wno-error=unused-but-set-global` to pass an existing unused
  test-global warning. Log `terminal-payload-commit-20261224.log`.
- `ps_proxy_pipeline_write_test`: NOT PASS. The Check harness ended
  with `Error in call to get_result` and no assertion result. The
  `strace` record shows the Check timer sent SIGKILL to its child;
  the specific test and cause are unresolved. Logs
  `terminal-payload-write-20261224.log` and
  `terminal-payload-write-strace-20261224.log` are preserved. This
  candidate is not claimed to pass that suite.

No live NFS or interoperation test ran. The whole-file proxy READ path
was inspected and built, but this fixture does not drive a synthetic
LAYOUTGET success through that entire path. Its terminal short-circuit
is covered at the stripe and NFS status boundaries, with that gap
remaining for focused integration qualification.
