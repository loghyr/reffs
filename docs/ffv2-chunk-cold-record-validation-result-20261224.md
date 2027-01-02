<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reject invalid V3 CHUNK block records on cold load

Date: 2026-12-24. Bead: `ds-w2isi`. This closes the narrow finding in the
[focused review](ffv2-chunk-cold-open-record-validation-review-20261224.md).

`chunk_store_load_checked()` now refuses a persisted block whose state is
outside the defined `EMPTY` through `COMMITTED` range, or whose checksum
value length exceeds its 64-byte record buffer, before converting or
attaching that block. `disk_to_block()` no longer silently clamps an
oversized length. The isolated fixture uses its own store, persists each
invalid record through the existing metadata writer, checks the direct
checked-load refusal for both cases, and checks that `chunk_store_get()`
does not replace the second invalid file with an empty store. It retains
the metadata file and checks its size after refusal.

The first test execution returned 88/89: its test binary had been rebuilt
against the **old library** because the test-directory make target does not
rebuild its library dependency. That log is preserved as
`chunk-record-validation-test-20261224.log`. After the ordinary top-level
build rebuilt `chunk_store.c` and an explicit test relink, the focused
`chunk_test` suite passed **89/89**, zero failures and errors. The build,
relink and passing test logs use the `chunk-record-validation-` prefix in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/`. No compiler
override, guest, live service, or kernel test was used. `git diff --check`
passed.

The adjacent repair writer also calls `chunk_store_get()`, so its existing
fixture was explicitly relinked against the same rebuilt library and passed
**33/33**. The separate `chunk-record-validation-repair-{build,test}-20261224.log`
files retain that result; it adds no invalid-record repair scenario.

This validates only two V3 record fields. Other format invariants, absent
metadata where prior custody is expected, in-place payload recovery,
retained generations, and lease-expiry sweep completion remain separate
gates. It does not change checksum semantics or activate repair.
