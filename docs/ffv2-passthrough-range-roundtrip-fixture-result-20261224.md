<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Synthetic PASSTHROUGH range write/read result

Date: 2026-12-24. Bead: `ds-y3m09`. Parent read fixture:
`ec9c658aa77399226e6fb3661c7f7ce2ea518c07`.

The offline PASSTHROUGH fixture now stores a full 8 KiB range write in
two synthetic 4 KiB DS blocks and reads those blocks back through the
production `ec_write_encoding_range` and `ec_read_encoding_range`
functions. The test checks exact per-server bytes, two CHUNK_WRITE calls,
two FINALIZE calls after both writes, two COMMIT calls after both
finalizations, per-server ordering, one-block offsets/counts, and an
exact 8 KiB readback. Its existing direct-read test also checks a
12-byte range crossing the shard boundary. The layout is XDR-encoded
and decoded by production `mds_layout_get`; file open/close,
device/session management, and DS operations are linker wrappers.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Relinked `ps_proxy_terminal_read_test`: 15 checks, 0 failures or
  errors (`passthrough-roundtrip-fixture-build-20261224.log`,
  `passthrough-roundtrip-fixture-test-20261224.log`). Existing RS
  terminal-status and layout-refusal tests remain in this run.
- Ordinary `make -j4`: exit 0
  (`passthrough-roundtrip-fixture-full-build-20261224.log`).
- `git diff --check`: exit 0.

This is a synthetic one-stripe client-path check. It does not establish
live DS behavior, multi-stripe or partial-write recovery, the proxy
NFS READ path (which currently selects RS `k=4,m=2`), or REPLICATED
range mapping. No kernel source, accepted ref, or runtime state changed.
