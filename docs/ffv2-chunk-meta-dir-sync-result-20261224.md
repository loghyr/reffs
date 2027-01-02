<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK metadata directory-sync result

Date: 2026-12-24. Bead: `ds-iuz4p`. This branch starts from the
cold-open refusal tip `cce8592df8c655f6b207c7a6120ffabc0cc6703a`.

`chunk_store_persist()` now syncs the state directory after ensuring
`chunks/` exists, then syncs `chunks/` after the temporary metadata file is
synced and renamed. A failed sync or temporary-file close returns an error;
`cs_dirty` is cleared only after the final directory sync succeeds. A retry
therefore retains the need to persist. An error after rename may leave the
new file visible, so a returned failure must not be interpreted as proof
that the previous file is still selected.

The ordinary host build passed. Explicit rebuilds and direct runs passed
`chunk_test` **88/88**, `chunk_repair_test` **33/33**, and `compose_test`
**8/8**, with no failures or errors. A traced `chunk_test` run also passed
**88/88** and recorded successful `fsync` calls on both its temporary
state directory and its `chunks/` subdirectory. Logs are under
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/` using the
`chunk-meta-dir-sync-*` names. The error branches were source-reviewed;
no directory-sync failure was injected in this run.

The existing ASan/UBSan build first stopped on the inherited
`lib/io/handler.c` unused-global warning under `-Werror`; its original
`chunk-meta-dir-sync-asan-build-20261224.log` is preserved. Rebuilding with
only that warning's error promotion disabled succeeded, and the instrumented
`chunk_test` passed **88/88** without a reported sanitizer diagnostic.
Those logs are under `/home/loghyr/obj/reffs-rs-md-vector-asan-20261224/`.

This improves the metadata rename boundary only. It does not atomically
publish payload bytes, inode length, metadata and operation result; it does
not supply retained predecessor generations, rollback, live DS recovery, or
runtime qualification. No guest, kernel, or production service ran.
