<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Synthetic FFv2 generation publication cuts

`scripts/chunk_v4_publication_model.py` is an **in-memory state-machine
fixture** for one successful CHUNK_WRITE position. It is not a filesystem
writer, durable publication implementation, replay cache, recovery service,
or a change to Reffs V3 storage. It has no file I/O. Its snapshot envelope
and receipt fields are experimental fixture bytes, not a selected on-disk
format or a wire extension.

The fixture treats a manifest and its one-position result receipt as a
single sealed abstract snapshot. The receipt names the store and file
identities, chunk index, full owner triple, SHA-256 of caller-supplied
request bytes, selected generation, assigned guard, success status,
stability, activation flag and verifier. The snapshot decoder bounds its
manifest and receipt counts before reading entries, verifies its digest,
refuses duplicate receipt keys, and requires every receipt's generation to
be referenced by the manifest. Cold selection verifies both present slots,
all referenced generation objects, and the receipt's owner and assigned
guard against the referenced object before choosing the highest sequence.
A changed request under the same recorded key is refused; an exact request
returns the stored receipt. A missing receipt returns `None` for the model
caller to adjudicate, **not** permission to reapply a write.

The publication cut function models these deliberately narrow observations:

| Cut | Cold images admitted by the fixture |
| --- | --- |
| Before object sync | Prior slot only; new object is absent. |
| After object sync or candidate sync | Prior slot only; new object may be unreferenced. |
| After slot rename, before directory sync | Either prior slot only or prior plus new slot. The fixture makes no prediction about which persists. |
| After successful slot directory sync | Prior plus complete new slot. |

Every present slot must be valid. The selector refuses an incomplete object,
a damaged snapshot, mismatched receipt identity, and equal-sequence snapshots
with different receipt bytes. It retains the older referenced object while
both slots are present. The deterministic tests exercise each cut and both
post-rename images; they do not simulate physical crashes, POSIX ordering, or
kernel/NFS behavior.

The fixture does **not** define the canonical request-entry byte encoding,
receipt retention after later generations, full multi-position result
reconstruction, server session replay lifetime, uncertainty after a failed
real directory sync, or a safe garbage-collection rule. The abstract
manifest-plus-receipt slot is assumed indivisible. A real filesystem design
must prove that property, or replace it with a journal and a cold recovery
rule, before a production writer can use it. Old-reader exclusion, V3
disposition, raw `i_db` route gating, mixed-peer checksum coverage and
physical Linux DS custody remain independent blockers.
