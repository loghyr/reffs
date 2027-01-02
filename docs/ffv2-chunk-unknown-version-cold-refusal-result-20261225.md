<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK unknown-version cold refusal fixture

Date 2026-12-25. Bead `ds-38osz`. Test-only Reffs commit `d8b7217dfd17c04fdef6cea21d54e786eb67698d` is clean and was read back exactly from private GitHub branch `ffv2-chunk-unknown-version-fixture-20261225`. Chunks draft `e597788be5336d9e013981427cf61ff0fec32e61` remains the semantic reference; this fixture does not assign a new format version.

The new `test_chunk_cold_open_refuses_unknown_version` in `lib/nfs4/tests/chunk_test.c` persists a synthetic V3 per-inode metadata file, verifies the file contains only its header, changes the header version to an intentionally unknown `UINT32_MAX`, syncs and closes it, and clears the cached store. It then checks `chunk_store_load_checked()` returns `-EIO` with no store, `chunk_store_get()` does not substitute an empty store, and the file size and entire header remain unchanged. This is a current-reader fixture, not an older-binary test.

Verification used configured Fedora build `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`, `config.status` SHA-256 `a6795eeec16f5dfb912a80a468de493989450f09ba7e51da667d23f8ef2a60b6`. Top-level `make -j4` passed; log `build.log` SHA-256 `3f16cbe358faec21194d0ba31f5a84d36520ebf12db042ad02cfb578a85ab863`. Explicit `make chunk_test` passed; final relink log `test-build-final.log` SHA-256 `7e1e5fa6bb2cf507261b5b70e677c56502fd76c322bf79305bb02f750567b276`. Final `./chunk_test` passed **91 checks, 0 failures, 0 errors**; `test-final.log` SHA-256 `783aefdf39f6f778e6a9d1684a87dbb8fb491ac2747e2aea95b1e4b5c3757a70`. The initial passing 91-check run and its relink logs are also retained as `test.log` and `test-build.log`. `git show --check` passed.

This supports only the current checked loader's cold refusal of an unknown header version. It does not make older Reffs binaries refuse the same image, exclude cached old processes, validate a future canonical record layout, or permit a format writer. The [old-reader audit](ffv2-reffs-canonical-old-reader-exclusion-audit-20261225.md) and [full-store namespace map](ffv2-canonical-store-namespace-audit-20261225.md) remain open design inputs to `ds-8a65b`.
