# Private V4 file-format selection fixture

`scripts/chunk_v4_format_model.py` adds a pure cold-selection seam around
the existing generation/snapshot fixtures. An already-decoded inode marker
chooses V1 or experimental V4. A V1 marker never selects a staged V4 root.
A V4 marker requires an exact inode number, store identity and nonzero file
birth identity match with the supplied root and selected snapshot. Missing,
damaged or ambiguous snapshots refuse selection. V3 sidecar or legacy
payload presence with a V4 marker also refuses selection.

The test represents a zero-truncated V4 file as an empty selected snapshot
with the **same** file birth identity. Reusing an inode number with a new
birth identity cannot select the old root. These are selection rules over
caller-supplied values, not a Reffs inode encoding or publication sequence.

The marker and root have no production writer or reader. The fixture does
not prove old-binary refusal, atomic marker/root publication, old-process
exclusion, backend persistence, superblock binding, or safe deletion and
inode reuse. The existing V3 store and production CHUNK handlers remain
unchanged. A V4 production route still requires a versioned inode record,
exclusive format transition and cold tests on both POSIX and RocksDB.

The abstract `transition_images` table treats root staging and marker
publication as separate cuts. Before marker rename, every cold image keeps
the V1 marker, even if a staged root name survives. Immediately after an
unsynced marker rename, either V1 or V4 may be present; the model permits
V4 only because the root was validated before that cut. After marker sync,
only V4 is modeled. These choices do not predict a filesystem's power-loss
image or establish that the root or inode marker really reached stable media.
