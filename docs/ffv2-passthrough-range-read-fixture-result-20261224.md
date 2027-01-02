<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Synthetic PASSTHROUGH range-read result

Date: 2026-12-24. Bead: `ds-3qhyo`. Parent admission patch:
`1dd46aa50c15cd6df4397f9a9d3e2fb1c42d08a2`.

The offline terminal-read fixture now supplies a successful FFv2
PASSTHROUGH layout with `k=2`, `m=0`, one 4 KiB block per data server,
and two distinct deterministic CHUNK_READ replies. The test calls the
production `ec_read_encoding_range` function through its layout decoder,
device/session resolution, and read loop. It checks every byte of the
8 KiB joined result and a 12-byte request crossing the 4 KiB boundary.
It also checks the layout, device, session, read, return, and error
counters. File open/close, device/session management, and CHUNK transport
are synthetic linker wrappers; no network or live DS is used.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Relinked `ps_proxy_terminal_read_test`: 14 checks, 0 failures or
  errors (`passthrough-read-fixture-build-20261224.log`,
  `passthrough-read-fixture-test-20261224.log`). This includes the
  existing RS terminal-status and layout-refusal tests.
- Ordinary `make -j4`: exit 0
  (`passthrough-read-fixture-full-build-20261224.log`).
- `git diff --check`: exit 0.

This qualifies the synthetic PASSTHROUGH read-range join only. It does
not qualify a write/read round trip, live storage, the proxy NFS READ
path (which currently selects RS `k=4,m=2`), or REPLICATED range mapping.
No kernel source, accepted ref, or runtime state changed.
