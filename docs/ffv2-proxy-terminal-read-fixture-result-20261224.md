<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Proxy READ terminal status fixture (2026-12-24)

Bead: `ds-9vby0`. Parent source: `ffv2-terminal-payload-status-20261224`
at `a25f3a05cca2c4d12d66be986fa7eeaaf2dd127b`.

`lib/nfs4/ps/tests/ps_proxy_terminal_read_test.c` builds a synthetic FFV2
RS 4+2 layout as XDR. Production `mds_layout_get()` decodes it, and the
real EC whole-file read, proxy READ shim, and `nfs4_op_read()` handle the
result. The fixture uses the real proxy-listener session borrow/release
and proxy-root file-handle lookup. Linker wrappers substitute external
GETDEVICEINFO, DS session lifetime, CHUNK_READ transport, and
LAYOUTRETURN. It starts no server, guest, or network session.

The terminal case supplies the pipeline's private
`FFV2_ERR_PAYLOAD_LOST` result for shard 0. It asserts one LAYOUTGET,
six device resolutions and session creations, one CHUNK_READ attempt,
no LAYOUTERROR, balanced six-session cleanup and one LAYOUTRETURN, and
the final NFS READ result `NFS4ERR_PAYLOAD_LOST` with no data.

The ordinary case supplies `-EIO` for shard 0 and five successful zero
shards. It asserts six CHUNK_READ attempts, one LAYOUTERROR, the same
balanced layout/session cleanup, and a successful 4,096-byte NFS READ.
This shows that an ordinary failed shard is not promoted to the terminal
status when the remaining shards reconstruct. It does not test the raw
CHUNK_READ XDR decoder, a live DS, nonzero payload reconstruction, or
durable damaged-range state; the existing `ec_pipeline_dispatch_test`
covers raw terminal status decoding separately.

Checks: full Reffs build succeeded; focused fixture built and ran
`2/2` passing tests. The initial fixture link and owner-tag failures
were corrected before this result; their observed outputs remain in the
session record. Build and final test logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`.
