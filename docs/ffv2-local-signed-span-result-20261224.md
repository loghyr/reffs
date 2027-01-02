<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 local short-circuit signed extent

Date: 2026-12-24. Bead: `ds-kwyub`. This follows the checked CHUNK
read/write dispatch and server write extent patches.

The EC local-dispatch path now checks the end-exclusive byte position
against `INT64_MAX` after converting a chunk index to bytes. The
installed local read/write callbacks check the same signed extent
before decoding a filehandle or touching a data block. This matches
their `off_t` cast and the signed inode size. The configured Reffs
build uses `-D_FILE_OFFSET_BITS=64`. Remote CHUNK block coordinates
retain their separate `uint64_t` range rule.

The dispatch fixture refuses an over-end local request without a
short-circuit count or callback invocation and accepts an adjacent
synthetic span whose end fits. Direct callback fixtures refuse both a
start beyond `INT64_MAX` and a start that fits but whose requested
length crosses it. The refused write leaves the local file size zero;
the refused read reports zero bytes and leaves its buffer unchanged.
The adjacent dispatch acceptance uses a recording callback and does
not allocate a giant sparse file.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`:

- Ordinary `make -j4`: exit 0 (`local-signed-span-full-build-20261224.log`).
- `ec_pipeline_dispatch_test`: 18/18
  (`local-signed-span-dispatch-test-20261224.log`).
- `ps_shortcircuit_test`: 13/13 after the final fixture assertion
  (`local-signed-span-callback-test2-20261224.log`).
- `git diff --check`: exit 0.

These are offline bounds tests. No live DS, kernel source, accepted ref,
or runtime state changed.
