<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs existing-file create attributes and layout-backed size

Source base `a430999717f4af5ce75a3c49af383f75f183bde6`, Bead `ds-6q5zf`. NFSv3 UNCHECKED CREATE may find an existing inode and then pass its requested attributes to `vfs_setattr()`. NFSv4 UNCHECKED OPEN(CREATE) similarly applies create attributes to an existing target through `nfs4_apply_createattrs()`. A size attribute on either route previously bypassed the NFSv3 SETATTR layout fence or NFSv4 SETATTR DS fan-out and could mutate the MDS-local data block.

Both existing-file routes now refuse a size-bearing request when the target inode has layout segments. The NFSv3 refusal occurs before any create attributes are applied. The NFSv4 refusal occurs after normal open access checks and before `nfs4_apply_createattrs()`. The new-file path and existing layout-free behavior are unchanged; metadata-only NFSv3 UNCHECKED CREATE remains allowed on the layout-backed file.

The configured ordinary build passed. Fresh direct-handler binaries passed **9/9 NFSv3** and **4/4 NFSv4** checks, with zero failures or errors. NFSv3 checks cover refusal with size, mode and local data unchanged, metadata-only success on the same layout, and layout-free size success. The NFSv4 test starts with a nonempty local data block, then verifies the FFv2 layout refuses OPEN(CREATE, size=0) without truncating it; existing layout-free success remains in that suite. `git diff --check` passed. Complete compressed traces and build logs are retained at `/home/loghyr/obj/reffs-existing-create-layout-fence-20261229/`; their identities are in the private evidence report.

This patch checks present in-memory layouts. It does not establish the V4 durable `ENABLED` marker or a cold missing-layout fence, and it is not live NFS qualification.
