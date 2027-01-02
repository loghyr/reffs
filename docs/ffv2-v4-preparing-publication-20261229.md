<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Isolated V4 PREPARING inode publication

`reffs_v4_inode_publish_preparing_at()` publishes only a validated experimental V4 PREPARING regular-file record beneath a caller-owned directory descriptor. It checks two distinct basenames and the record before creating a file. It creates the caller-named temporary file exclusively, writes the complete encoded record, checks its file sync and close, links it to an absent final name without replacement, removes the temporary name and checks the directory sync. The caller serializes the directory and supplies authoritative store/filesystem/file-birth identities.

The result reports whether the final name was linked. A file-sync failure leaves the temporary file for explicit disposition and reports `linked = false`. A directory-sync failure reports an error with `linked = true`; visibility during the same process is not durable-success evidence, and a later caller must cold-read and adjudicate the final name. An existing final name or temporary name is not overwritten. ENABLED is refused before file creation; this helper performs no root validation and cannot admit canonical CHUNK I/O.

The configured ordinary and Clang ASan/UBSan FS builds and selected tests passed 7/7 each. The fixture covers successful cold read of PREPARING, no-replace and temp collision, invalid identity/phase refusal, file-sync and directory-sync stops, and the read-only loader's earlier bounded controls. Test-created directories were removed by fixture teardown. Logs are retained privately under `evidence/reffs-v4-c-preparing-publication-20261229/` in reffs-docs.

No production backend calls this helper. It does not touch V1 metadata, V3 CHUNK bytes, filehandle admission, a durable V4 root, or the separately required checked ENABLED transition. The preserved V1-root-staging note remains an alternative design, not an active admission path.
