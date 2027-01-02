# SPDX-FileCopyrightText: 2023 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

SUBDIRS = tests

AM_CFLAGS = -Im4 -I. \
	-I$(top_srcdir)/lib/include	\
	-I$(top_builddir)/lib/xdr	\
	$(PTHREAD_CFLAGS)		\
	$(URCU_CFLAGS)			\
	$(URCU_CDS_CFLAGS)		\
	$(TIRPC_CFLAGS)			\
	$(OPENSSL_CFLAGS)		\
	$(ZSTD_CFLAGS)			\
	$(FUSE_CFLAGS)

lib_LTLIBRARIES = libreffs_fs.la
libreffs_fs_la_SOURCES = \
	client.c \
	client_match.c \
	data_block.c \
	dirent.c \
	evictor.c \
	filehandle.c \
	filehandle_v2.c \
	fs.c \
	inode.c \
	layout_segment.c \
	lock.c \
	ns.c \
	root_identity.c \
	sb_registry.c \
	stateid.c \
	super_block.c \
	v4_inode_codec.c \
	v4_inode_io.c \
	v4_inode_legacy.c \
	v4_filehandle_codec.c \
	v4_manifest_codec.c \
	v4_native_binding.c \
	v4_rocksdb_binding.c \
	v4_rocksdb_birth.c \
	v4_rocksdb_birth_index.c \
	v4_rocksdb_birth_counter.c \
	v4_rocksdb_edge.c \
	v4_rocksdb_root_inode.c \
	v4_rocksdb_directory_inode.c \
	v4_rocksdb_cold_tree.c \
	v2_policy_codec.c \
	v2_policy_io.c \
	v2_registry_codec.c \
	v2_registry_io.c \
	v2_registry_publish_fixture.c \
	v1_policy_transition.c \
	v4_retained_root_codec.c \
	v4_retained_root_join.c v4_retained_root_successor.c \
	v4_retained_root_file.c \
	v4_retained_root_publish.c \
	vfs.c

# fuse.c wraps libfuse callbacks for a userspace mount utility and
# is only needed on Linux at the moment.  Its callback signatures
# target libfuse2-era APIs (4-arg readdir) while FreeBSD ships only
# libfuse3 (5-arg).  macOS's macFUSE has its own Apple-specific
# extensions and a separate porting story.  Port separately; for
# now, skip on FreeBSD and Darwin.
if !HOST_FREEBSD
if !HOST_DARWIN
libreffs_fs_la_SOURCES += fuse.c
endif
endif

libreffs_fs_la_LIBADD = $(top_builddir)/lib/backends/libbackends.la \
	$(OPENSSL_LIBS)
