# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

AM_CFLAGS = \
	-I$(top_srcdir)/lib/nfs4/include \
	-I$(top_srcdir)/lib/include \
	-I$(top_srcdir)/third_party/blake3 \
	-I$(top_builddir)/lib/xdr \
	$(OPENSSL_CFLAGS) \
	$(TIRPC_CFLAGS)

noinst_LTLIBRARIES = libreffs_nfs4_common.la libreffs_nfs4_cold.la

libreffs_nfs4_common_la_SOURCES = checksum.c v4_checksum_plan.c v4_generation_codec.c \
	v4_generation_join.c v4_retained_generation_codec.c \
	v4_retained_generation_file.c \
	v4_ioerr_receipt.c v4_ioerr_receipt_io.c \
	v4_issued_layout.c v4_issued_layout_io.c v4_issued_layout_scan.c \
	v4_ioerr_batch.c v4_ioerr_batch_io.c v4_grant_return_bind.c \
	v4_grant_return_stage.c v4_grant_return_recover.c \
	v4_return_outcome.c v4_return_scope.c
libreffs_nfs4_common_la_LIBADD = \
	$(top_builddir)/third_party/blake3/libblake3.la \
	$(OPENSSL_LIBS) \
	$(ZLIB_LIBS)

# Offline V4 cold selection calls the FS manifest decoder. Keep that
# dependency out of common: PS clients deliberately link without FS.
libreffs_nfs4_cold_la_SOURCES = v4_cold_select.c v4_cold_file.c \
	v4_retained_complete.c v4_return_directory.c
libreffs_nfs4_cold_la_LIBADD = \
	libreffs_nfs4_common.la \
	$(top_builddir)/lib/fs/libreffs_fs.la
