<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs canonical CHUNK format: old-reader exclusion audit

Date: 2026-12-25 UTC. Bead: `ds-rnzdz`. Read-only source baseline:
Reffs `a164cfec8dcaca0781e171db5042d15d1dcd2c38`; published
Chunks draft `e597788be5336d9e013981427cf61ff0fec32e61`. This
audit examines whether a metadata version increment alone would keep
an older Reffs process from treating canonical stored checksums as
payload-only V3 values. No new format, retained store, build or
runtime process was changed.

## Current reader and writer

`CHUNK_STORE_VERSION` is 3. The metadata path is
`<state_dir>/chunks/<inode>.meta`. `chunk_store_persist()` writes the
fixed header, block records and escrow records to a temporary file,
syncs it, renames it over that path, then syncs the directory. Each
block record has a checksum algorithm, length and value, but no
coverage-version field. The on-disk record size is pinned at 184
bytes. The in-memory generation carries guard and owner fields;
the stored checksum value currently retains the request's
payload-only meaning, not the published stored-header meaning.

At this source tip, `chunk_store_load_checked()` requires the exact
magic, version 3, owning inode and bounded counts before publishing a
store. A mismatched version returns `-EIO` with no store. Its direct
`chunk_store_get()` caller creates a fresh store only on `-ENOENT`,
not on `-EIO`. The CHUNK_READ cold path and zero-size SETATTR checks
also use the checked loader. The committed cold-open refusal test
exercises short/corrupt metadata and observes no substituted store.
This is **source evidence** that this current code rejects a future
different version on cold load; it is not an executed future-version
test or a proof about a deployed binary.

## Older source history and consequence

The inspected metadata history includes V1 at `a1236409`, V2 before
`eb216d23`, and V3 before the cold-open refusal fix `691e16a9`.
Their loader checks the header version for exact equality, then
returns `NULL` on mismatch. Their `chunk_store_get()` treats any
`NULL` load result as absence and constructs a fresh in-memory store.
The pre-fix V3 source confirms this behavior immediately before
`691e16a9`. The old persistence path writes its own format to the
same per-inode metadata pathname. Consequently, **a version bump
alone is not an old-writer exclusion mechanism** for those inspected
sources: if such a process can access the same state directory and
reach a metadata write, its fallback can replace the newer file.
An already cached in-memory store also bypasses cold version checks
until the process stops. This is a source-level compatibility hazard,
not a claim that any such old process is currently deployed or that
an overwrite occurred.

Only the cited source revisions were inspected. There is no inventory
here of every previously built binary, deployment, container image,
or permitted reader of the target state directory. The existing
`static_assert` on record size protects current compilation from
accidental layout drift; it does not constrain an already built
reader. Moving only the new metadata to a different path would leave
an old process free to create its own V3 metadata for the same inode,
so pathname separation alone does not establish a single authority.

## Required boundary before a canonical writer

1. Name the allowed old-binary set and the private store identity.
   Quiesce and exclude every old process before the first new-format
   write. Use a new, exclusive service/storage namespace or another
   enforceable exclusion that covers metadata, payload and inode
   identity together. Preserve existing V3 bytes; no in-place
   reinterpretation is established here.
2. Specify a new header/version and a coverage discriminator for
   every stored checksum record. Keep the accepted generation's
   guard, owner, payload ID, effective length and payload available
   as one verified snapshot. A newer reader must refuse an old
   payload-only value as canonical, and a failed readmission must not
   create a substitute store.
3. On private disposable copies, validate the exact new reader's
   refusal of V3, its acceptance of only well-formed new records,
   and the behavior of each permitted old binary against a new image.
   Include a previously loaded old process in the exclusion proof;
   cold-loader tests alone do not cover it. Preserve source/config
   identities, logs and failed results. Do not activate a writer or
   infer live safety from a synthetic header edit.

The conservative empty-store/homogeneous-peer policy in
[the cutover boundary](ffv2-canonical-checksum-cutover-boundary-20261224.md)
remains a candidate. This audit strengthens its prerequisite: old
process exclusion must be proven outside the metadata version check.
The Reffs retained-generation publication problem and Linux floor
and record tagging remain separate open prerequisites in `ds-8a65b`.
