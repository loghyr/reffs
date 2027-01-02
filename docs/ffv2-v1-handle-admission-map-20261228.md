<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs V1 file-handle admission and FFv2 file-incarnation join

Read-only source map, 2026-12-28. Bead `ds-17wue`. Source baseline:
`92c41dd7bdf57d31f154089c285ac28c771301ee`. This map assigns no
new handle or inode format and changes no admission behavior.

## Current identity and entry paths

`lib/include/reffs/filehandle.h` fixes the V1 wire handle at 24 bytes:
version, three reserved words, superblock ID and inode number. It has
no file-incarnation token. `network_file_handle_construct()` in
`lib/fs/filehandle.c:21-38` sets version 1 and the two numeric IDs.
`inode_find()` in `lib/fs/inode.c:532-551` looks up only the inode number
within a selected superblock. It does not compare a persisted file
incarnation.

| Path | Current check before inode use | Required future join |
| --- | --- | --- |
| NFSv4 `PUTFH` (`lib/nfs4/server/filehandle.c:43-100`) | Requires the 24-byte length and nonzero superblock/inode IDs; selects a listener-scoped superblock and calls `inode_find`. It does not check the supplied version or reserved words and copies only the two IDs into `c_curr_nfh`. The same numeric pair can keep the already pinned `c_inode`. | Decode a defined version and its full identity; compare a token against the pinned or newly loaded authoritative inode before the compound can run CHUNK or ordinary I/O. A different token must invalidate the same-number cached inode path. |
| NFSv4 root/lookup/open/save/restore/get (`filehandle.c:18-37, 102-273`, `dir.c:235-270`, `file.c:600-625,1110-1128`) | Root and path operations change the current numeric IDs; `SAVEFH`/`RESTOREFH` copy the in-memory handle and restore resolves by inode number; `GETFH` copies that in-memory struct. | Every handle-producing path must populate the new identity, and restore must recheck it. A change only in `PUTFH` would leave emitted handles and internally selected files unbound. |
| NFSv3 handlers (`lib/nfs3/server.c`, e.g. `GETATTR:190-222`, `SETATTR:277-320`) | Check the handle length, then select superblock and inode by the two numeric IDs. The inspected handlers do not check `nfh_vers`. | Either exclude NFSv3 from a canonical private namespace or give its admission and emitted handles the same incarnation rule. |
| Local dstore (`lib/nfs4/dstore/dstore_ops_local.c:45-76`) | Requires the 24-byte length, then uses the numeric IDs; no version check in this helper. | Bind local create/read/write/commit/delete calls to the authoritative file token before access. |
| PS short-circuit (`lib/nfs4/ps/ps_shortcircuit.c:45-95`) | Rejects a version other than `FILEHANDLE_VERSION_CURR` and undersized input, then resolves by the two numeric IDs. The decoder permits a longer buffer. | Define exact new length/version and verify the token after inode lookup; the present version check alone does not bind an incarnation. |
| CHUNK trust/store (`lib/nfs4/server/chunk.c:421-470,900-940,1779-1795`) | The trust lookup and its file check use the current superblock/inode numbers. Store metadata is selected by inode number and can be cached in `i_chunk_store`. | Bind the validated grant, authoritative inode, selected manifest and generation object to one file token. A cached store needs the same check as a cold load. |

The NFSv4 source also has an immediate handle-version observation:
`compound_alloc()` zero-initializes the compound
(`lib/nfs4/server/compound.c:145-159`); `PUTROOTFH` and `PUTFH` assign
only `nfh_sb`/`nfh_ino`, while `GETFH` copies all 24 bytes. Therefore a
fresh `PUTROOTFH; GETFH` or `PUTFH; GETFH` compound can emit a handle
whose version word remains zero. This is a source-derived result, not an
executed RPC result. It is distinct from the proposed V2 incarnation
format and should be corrected with a focused fixture before relying on
NFSv4 emitted handles for the canonical path.

## Boundary for a later implementation

A token-bearing handle alone is insufficient if the authoritative inode
record remains V1 or if old processes can open the same private root.
Conversely, a V2 inode token without a handle or a proved no-reuse policy
cannot distinguish a stale V1 handle after numeric inode reuse. The
[file-incarnation prerequisite](ffv2-reffs-canonical-file-incarnation-design-20261225.md)
and [old-reader exclusion audit](ffv2-reffs-canonical-old-reader-exclusion-audit-20261225.md)
remain controlling. A later patch must specify both backend codecs,
durable publication order and exact mixed-version refusal before any
canonical CHUNK writer is enabled. No current deployment, stale-handle
collision or live corruption is inferred from this source map.
