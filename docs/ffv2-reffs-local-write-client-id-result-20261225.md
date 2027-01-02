<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 PS local write client ID guard

Bead `ds-aivqq`. Source commit `4d2c5d9bcb4cc9b09bc82c5400dd1b24552d77e5`, read back at the exact hash from private GitHub branch `ffv2-local-write-client-id-20261225`.

The PS local write shortcut preceded the direct CHUNK RPC guard. An FFv2 layout with a reserved `ffv2m_client_id` could therefore reach the local write hook even though the RPC path refused it. `ec_chunk_write` now checks that field before choosing either dispatch path. Flexible Files v1 behavior is unchanged.

The new dispatch test first demonstrated the gap: the pre-source run had one expected failure in 31 checks because a local write with an unassigned ID returned success. After the patch, it verifies that both reserved IDs reach neither local hook nor RPC, that an assigned FFv2 ID reaches the local hook, and that a v1 local write with its preexisting ID convention still succeeds. The final ordinary and ASan/UBSan dispatch runs each passed 31/31 after explicit relink. `git diff --check` passed. Logs, including the initial failing run, are in `/home/loghyr/obj/ffv2-reffs-local-id-20261225/evidence/`.

This is an offline PS dispatch result. It does not qualify live I/O, loose coupling, or a canonical checksum cutover.
