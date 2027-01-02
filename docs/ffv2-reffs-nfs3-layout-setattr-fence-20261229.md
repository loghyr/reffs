<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs NFSv3 size changes on layout-backed files

At source `8a3f76d2779a37bc468de6a36ff4d606cc4d10ed`, NFSv3 READ and WRITE already refused local data I/O for FFv2 layouts. NFSv3 SETATTR converted `size` and called `vfs_setattr()` directly; that routine can create or resize the local data block. NFSv3 had no DS truncate fan-out on this path. The `ds-7q8li` change refuses the complete SETATTR request with `NFS3ERR_IO` when it requests a size change on any inode with layout segments. It makes this decision before `vfs_setattr()` can apply other attributes or mutate local data. A metadata-only SETATTR remains available.

The direct NFSv3 handler fixture passed **8/8** checks after the patch, with zero failures or errors. Its cases verify FFv2 size refusal with size, mode and data-block identity unchanged; a metadata-only mode change on the same layout; a layout-free size change; and refusal on a legacy layout. The configured ordinary build and fresh test link passed. `git diff --check` passed. The complete compressed test trace is `/home/loghyr/obj/reffs-nfs3-layout-setattr-20261229/inband-layout-8.log.gz`, SHA-256 `9bdf075d590e534b50dfedc1e4ef9a92439f185e4f6d595c41273727649d0bbc`. The build log SHA-256 is `e8c7e28701d4c2099adb24827544c54f049efbc9f295bf6eb97d53bf08d8c0ea`; selected test-link log SHA-256 is `6cfe99f0c5780e11013173a2d0957cdf22a29f0c0f16c4bd4751509180d818eb`.

This is a present-layout guard. The V1 POSIX and RocksDB cold inode loaders have no independent durable marker to distinguish an absent layout record from an intentionally layout-free inode. The V4 `PREPARING` → validated root → `ENABLED` contract must establish that cold distinction before canonical admission. No live NFS, restart or canonical V4 test is claimed here.
