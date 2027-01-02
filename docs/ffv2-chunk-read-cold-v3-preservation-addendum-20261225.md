<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Cold V3 oversized-hole preservation addendum

At Reffs source `e25f098f7d8992c1de273b67dcf752b131ec84b7`, a new host fixture persists a V3 chunk metadata file with a nominal stride of `CHUNK_MAX_PAYLOAD_BYTES + 1` and a synthetic hole. It saves the complete metadata bytes, destroys the in-memory store, then issues CHUNK_READ through the cold-load path. The reply is operation-wide `NFS4ERR_REP_TOO_BIG`; the reloaded nominal stride remains exact; the metadata file's size and every byte match the saved copy after the refusal. The fixture does not resize or migrate the store.

The affected ordinary CHUNK suite passed **100/100** after explicit relink. The ASan/UBSan suite passed **100/100** with leak detection and halt on sanitizer error. The earlier 99/99 CHUNK and 35/35 REPAIR evidence remains preserved in the [main result](ffv2-chunk-read-budget-geometry-result-20261225.md). The new [evidence packet](evidence/ffv2-chunk-read-cold-v3-20261225.tar.gz) has SHA-256 `163a7dccd28e52c388ee8075a8450adcace105f26282e14327911d142b077876`; its inner manifest has SHA-256 `24a75ccfba77662e574d37f8fcc57af8892864fe01d4dadebd4ea8c1d4aa56cb`. `git diff --check` passed. The source commit was read back at the exact hash from private GitHub branch `ffv2-chunk-read-budget-20261225`.

This is a synthetic V3 host fixture, not a read of an operator's retained store or a live NFS result. The split draft still needs Tom's geometry and protocol-ceiling wording.
