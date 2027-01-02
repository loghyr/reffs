# SPDX-FileCopyrightText: 2023 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

SUBDIRS = third_party lib scripts src tools LICENSES

ACLOCAL_AMFLAGS = -Im4

pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = reffs.pc

# Include internal build headers in release tarballs, even when they are not installed.
EXTRA_DIST = README.md LICENSE CONTRIBUTING.md INSTALL reffsd.service.in \
	lib/backends/rocksdb_keys.h \
	lib/ec/gf.h \
	lib/ec/matrix.h \
	lib/ec/mojette.h \
	lib/include/reffs/backend.h \
	lib/include/reffs/client_match.h \
	lib/include/reffs/cmp.h \
	lib/include/reffs/coding_spec.h \
	lib/include/reffs/context.h \
	lib/include/reffs/darwin_rpc_compat.h \
	lib/include/reffs/dstore.h \
	lib/include/reffs/dstore_ops.h \
	lib/include/reffs/ec.h \
	lib/include/reffs/errno.h \
	lib/include/reffs/evictor.h \
	lib/include/reffs/ffv2_prototype.h \
	lib/include/reffs/filehandle_v2.h \
	lib/include/reffs/fixed_inventory.h \
	lib/include/reffs/fixed_layout.h \
	lib/include/reffs/identity_map.h \
	lib/include/reffs/identity_types.h \
	lib/include/reffs/idmap.h \
	lib/include/reffs/layout_segment.h \
	lib/include/reffs/lock.h \
	lib/include/reffs/migration_persist.h \
	lib/include/reffs/mount3.h \
	lib/include/reffs/nlm_lock.h \
	lib/include/reffs/persist_ops.h \
	lib/include/reffs/root_identity.h \
	lib/include/reffs/runway.h \
	lib/include/reffs/sb_registry.h \
	lib/include/reffs/server_persist.h \
	lib/include/reffs/source_bind.h \
	lib/include/reffs/tls_client.h \
	lib/include/reffs/trace/dstore.h \
	lib/include/reffs/trace/lifecycle.h \
	lib/include/reffs/trace/nlm.h \
	lib/include/reffs/trace/security.h \
	lib/include/reffs/v1_policy_transition.h \
	lib/include/reffs/v2_policy_codec.h \
	lib/include/reffs/v2_policy_io.h \
	lib/include/reffs/v2_registry_codec.h \
	lib/include/reffs/v2_registry_io.h \
	lib/include/reffs/v4_filehandle_codec.h \
	lib/include/reffs/v4_inode_codec.h \
	lib/include/reffs/v4_inode_io.h \
	lib/include/reffs/v4_inode_legacy.h \
	lib/include/reffs/v4_manifest_codec.h \
	lib/include/reffs/v4_native_binding.h \
	lib/include/reffs/v4_retained_root_codec.h \
	lib/include/reffs/v4_retained_root_file.h \
	lib/include/reffs/v4_rocksdb_binding.h \
	lib/include/reffs/v4_rocksdb_birth.h \
	lib/include/reffs/v4_rocksdb_birth_counter.h \
	lib/include/reffs/v4_rocksdb_birth_index.h \
	lib/include/reffs/v4_rocksdb_cold_tree.h \
	lib/include/reffs/v4_rocksdb_directory_inode.h \
	lib/include/reffs/v4_rocksdb_edge.h \
	lib/include/reffs/v4_rocksdb_probe.h \
	lib/include/reffs/v4_rocksdb_reservation.h \
	lib/include/reffs/v4_rocksdb_root_inode.h \
	lib/include/reffs/v4_rocksdb_root_inode_v2.h \
	lib/include/reffs/vfs.h \
	lib/io/io_internal.h \
	lib/io/kqueue_common.h \
	lib/io/ring_internal.h \
	lib/io/tsan_io.h \
	lib/nfs3/nfs3.h \
	lib/nfs4/client/ec_client.h \
	lib/nfs4/client/host_port.h \
	lib/nfs4/client/mds_tls_xprt.h \
	lib/nfs4/dstore/ds_renewal.h \
	lib/nfs4/dstore/ds_renewal_internal.h \
	lib/nfs4/dstore/dstore_fanout.h \
	lib/nfs4/dstore/dstore_wcc.h \
	lib/nfs4/dstore/ffv2_prototype_internal.h \
	lib/nfs4/include/nfs4/cb.h \
	lib/nfs4/include/nfs4/changeid.h \
	lib/nfs4/include/nfs4/chunk_checksum.h \
	lib/nfs4/include/nfs4/chunk_epoch.h \
	lib/nfs4/include/nfs4/chunk_store.h \
	lib/nfs4/include/nfs4/ffv2_grant_id.h \
	lib/nfs4/include/nfs4/lease_reaper.h \
	lib/nfs4/include/nfs4/migration_record.h \
	lib/nfs4/include/nfs4/owner.h \
	lib/nfs4/include/nfs4/proxy_assignment_queue.h \
	lib/nfs4/include/nfs4/proxy_deviceid.h \
	lib/nfs4/include/nfs4/proxy_stateid.h \
	lib/nfs4/include/nfs4/session.h \
	lib/nfs4/include/nfs4/trust_stateid.h \
	lib/nfs4/include/nfs4/v4_checksum_plan.h \
	lib/nfs4/include/nfs4/v4_cold_file.h \
	lib/nfs4/include/nfs4/v4_cold_select.h \
	lib/nfs4/include/nfs4/v4_generation_codec.h \
	lib/nfs4/include/nfs4/v4_generation_join.h \
	lib/nfs4/include/nfs4/v4_grant_return_bind.h \
	lib/nfs4/include/nfs4/v4_grant_return_recover.h \
	lib/nfs4/include/nfs4/v4_grant_return_stage.h \
	lib/nfs4/include/nfs4/v4_ioerr_batch.h \
	lib/nfs4/include/nfs4/v4_ioerr_batch_io.h \
	lib/nfs4/include/nfs4/v4_ioerr_receipt.h \
	lib/nfs4/include/nfs4/v4_ioerr_receipt_io.h \
	lib/nfs4/include/nfs4/v4_issued_layout.h \
	lib/nfs4/include/nfs4/v4_issued_layout_io.h \
	lib/nfs4/include/nfs4/v4_retained_complete.h \
	lib/nfs4/include/nfs4/v4_retained_generation_codec.h \
	lib/nfs4/include/nfs4/v4_retained_generation_file.h \
	lib/nfs4/include/nfs4/v4_return_directory.h \
	lib/nfs4/include/nfs4/v4_return_outcome.h \
	lib/nfs4/include/nfs4/v4_return_scope.h \
	lib/nfs4/ps/ec_pipeline_internal.h \
	lib/nfs4/ps/ps_discovery.h \
	lib/nfs4/ps/ps_inode.h \
	lib/nfs4/ps/ps_local_addr.h \
	lib/nfs4/ps/ps_mount_client.h \
	lib/nfs4/ps/ps_owner.h \
	lib/nfs4/ps/ps_proxy_ops.h \
	lib/nfs4/ps/ps_proxy_ops_internal.h \
	lib/nfs4/ps/ps_renewal.h \
	lib/nfs4/ps/ps_renewal_internal.h \
	lib/nfs4/ps/ps_sb.h \
	lib/nfs4/ps/ps_security.h \
	lib/nfs4/ps/ps_shortcircuit.h \
	lib/nfs4/ps/ps_state.h \
	lib/nfs4/ps/ps_write_buffer.h \
	lib/nfs4/ps/ps_write_buffer_internal.h \
	lib/nfs4/tests/nfs4_test_harness.h \
	lib/nlm/nlm.h \
	lib/nsm/nsm.h \
	lib/rpc/gss_context.h \
	lib/rpc/tests/mount_test.h \
	lib/rpc/tests/nfsv3_test.h \
	src/reffs_registry_counter.h \
	third_party/tomlc99/toml.h

systemddir = $(prefix)/lib/systemd/system
systemd_DATA = reffsd.service

TARBALL = $(PACKAGE)-$(VERSION).tar.bz2

$(TARBALL): dist-bzip2

mrproper:
	git clean -f -x -d

style:
	find . \( -name xdr -o -name third_party \) -prune -o \( ! -name 'config.h' -name '*.[ch]' \) -print | tr '\n' '\0' | xargs -0 -n1 clang-format --dry-run -Werror

fix-style:
	find . \( -name xdr -o -name third_party \) -prune -o \( ! -name 'config.h' -name '*.[ch]' \) -print | tr '\n' '\0' | xargs -0 -n1 clang-format -i

scanbuild:
	scan-build make

# Generate compile_commands.json for clangd / IDE tooling and symlink it
# back into the source tree so editors find it at the project root.
# Run this once after "configure && make"; re-run whenever you add or
# remove source files or change compiler flags.
#   cd ~/build && ../reffs/configure ... && make compile_commands
compile_commands:
	bear -- $(MAKE) $(AM_MAKEFLAGS)
	$(LN_S) -f $(abs_builddir)/compile_commands.json $(abs_top_srcdir)/compile_commands.json

tidy:
	bear -- make
	find . \( -name xdr -o -name third_party \) -prune -o \( -name "*.c" -o -name "*.cpp" \) -print | xargs clang-tidy -p . -header-filter=.*

RPM_BUILD_DIR = ../rpmbuild

.PHONY: rpm

rpm: $(TARBALL)
	cp $(TARBALL) $(RPM_BUILD_DIR)/SOURCES/
	cp $(PACKAGE).spec $(RPM_BUILD_DIR)/SPECS/
	rpmbuild -ba 	\
		--define="_debug_enabled $(DEBUG_ENABLED)" \
		--define="_asan_enabled $(ASAN_ENABLED)" \
		--define="_tsan_enabled $(TSAN_ENABLED)" \
		--define="_lsan_enabled $(LSAN_ENABLED)" \
		--define="_ubsan_enabled $(UBSAN_ENABLED)" \
		--define "__python python3" \
		~/rpmbuild/SPECS/$(PACKAGE).spec
