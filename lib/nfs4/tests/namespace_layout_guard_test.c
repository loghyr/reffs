/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <check.h>

#include "nfsv42_xdr.h"
#include "reffs/filehandle.h"
#include "reffs/fixed_layout.h"
#include "reffs/inode.h"
#include "reffs/super_block.h"
#include "reffs/vfs.h"
#include "nfs4/compound.h"
#include "nfs4/errors.h"
#include "nfs4/ops.h"
#include "../ps/ps_inode.h"
#include "../ps/ps_sb.h"

#include "nfs4_test_harness.h"

static struct super_block *test_sb;
static struct inode *test_root;
static struct authunix_parms test_ap;

static struct inode *create_file(const char *name)
{
	struct inode *inode = NULL;

	ck_assert_int_eq(vfs_create(test_root, name, 0600, &test_ap, &inode,
				    NULL, NULL),
			 0);
	ck_assert_ptr_nonnull(inode);
	return inode;
}

static struct inode *lookup_file(const char *name)
{
	struct inode *inode = inode_name_get_inode(test_root, (char *)name);

	ck_assert_ptr_nonnull(inode);
	return inode;
}

static void setup(void)
{
	nfs4_test_setup();
	test_sb = super_block_find(SUPER_BLOCK_ROOT_ID);
	ck_assert_ptr_nonnull(test_sb);
	test_root = inode_find(test_sb, INODE_ROOT_ID);
	ck_assert_ptr_nonnull(test_root);
	memset(&test_ap, 0, sizeof(test_ap));
}

static void teardown(void)
{
	inode_active_put(test_root);
	super_block_put(test_sb);
	nfs4_test_teardown();
}

START_TEST(test_remove_rejects_rebound_name)
{
	struct inode *selected = create_file("remove-selected");
	struct inode *replacement = create_file("remove-replacement");
	struct inode *found;

	ck_assert(nfs4_layout_remove_lock(selected));
	ck_assert_int_eq(vfs_rename(test_root, "remove-selected", test_root,
				    "remove-parked", &test_ap, NULL, NULL, NULL,
				    NULL),
			 0);
	ck_assert_int_eq(vfs_rename(test_root, "remove-replacement", test_root,
				    "remove-selected", &test_ap, NULL, NULL,
				    NULL, NULL),
			 0);
	replacement->i_layout_barrier.active = true;

	ck_assert_int_eq(vfs_remove_expected_reject_chunked(
				 test_root, "remove-selected", selected,
				 &test_ap, NULL, NULL),
			 -EAGAIN);
	ck_assert_uint_eq(atomic_load_explicit(&replacement->i_nlink,
					       memory_order_acquire),
			  1);
	found = lookup_file("remove-selected");
	ck_assert_ptr_eq(found, replacement);
	inode_active_put(found);

	nfs4_layout_remove_unlock(selected);
	replacement->i_layout_barrier.active = false;
	ck_assert_int_eq(vfs_remove(test_root, "remove-selected", &test_ap,
				    NULL, NULL),
			 0);
	ck_assert_int_eq(vfs_remove(test_root, "remove-parked", &test_ap, NULL,
				    NULL),
			 0);
	inode_active_put(replacement);
	inode_active_put(selected);
}
END_TEST

START_TEST(test_link_refuses_known_chunk_saved_source)
{
	struct inode *source = create_file("link-chunk-source");
	struct nfs4_client *control = calloc(1, sizeof(*control));
	nfs_argop4 arg = { .argop = OP_LINK };
	nfs_resop4 result = { .resop = OP_LINK };
	COMPOUND4args args = {
		.argarray = { .argarray_len = 1, .argarray_val = &arg },
	};
	COMPOUND4res response = {
		.resarray = { .resarray_len = 1, .resarray_val = &result },
	};
	struct compound compound = {
		.c_curr_op = 0,
		.c_inode = test_root,
		.c_curr_sb = test_sb,
		.c_saved_sb = test_sb,
		.c_args = &args,
		.c_res = &response,
		.c_ap = test_ap,
	};
	struct inode *found;
	uint64_t nlink, changeid;

	ck_assert_ptr_nonnull(control);
	compound.c_curr_nfh.nfh_sb = test_sb->sb_id;
	compound.c_curr_nfh.nfh_ino = test_root->i_ino;
	compound.c_saved_nfh.nfh_sb = test_sb->sb_id;
	compound.c_saved_nfh.nfh_ino = source->i_ino;
	arg.nfs_argop4_u.oplink.newname.utf8string_val = "link-chunk-blocked";
	arg.nfs_argop4_u.oplink.newname.utf8string_len =
		strlen("link-chunk-blocked");
	source->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
				INODE_IS_CHUNKED_DATA_FILE;
	ck_assert_int_eq(inode_chunked_state(source), INODE_CHUNKED_YES);
	nlink = atomic_load_explicit(&source->i_nlink, memory_order_acquire);
	changeid = atomic_load_explicit(&test_root->i_changeid,
					memory_order_acquire);
	/* The VFS decision must also refuse under the source attribute lock. */
	ck_assert_int_eq(vfs_link_reject_chunked(source, test_root,
						 "link-vfs-blocked", &test_ap),
			 -ENOTSUP);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "link-vfs-blocked"));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);
	ck_assert_uint_eq(nfs4_op_link(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oplink.status, NFS4ERR_NOTSUPP);
	ck_assert(nfs4_error_valid_for_op(OP_LINK,
					  result.nfs_resop4_u.oplink.status));
	ck_assert_ptr_null(
		inode_name_get_inode(test_root, "link-chunk-blocked"));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);

	control->nc_exchgid_flags = EXCHGID4_FLAG_USE_PNFS_MDS;
	compound.c_nfs4_client = control;
	ck_assert_uint_eq(nfs4_op_link(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oplink.status, NFS4_OK);
	found = lookup_file("link-chunk-blocked");
	ck_assert_ptr_eq(found, source);
	inode_active_put(found);
	ck_assert_int_eq(vfs_remove(test_root, "link-chunk-blocked", &test_ap,
				    NULL, NULL),
			 0);

	compound.c_nfs4_client = NULL;
	source->i_attr_flags &= ~INODE_IS_CHUNKED_DATA_FILE;
	arg.nfs_argop4_u.oplink.newname.utf8string_val = "link-ordinary";
	arg.nfs_argop4_u.oplink.newname.utf8string_len =
		strlen("link-ordinary");
	ck_assert_uint_eq(nfs4_op_link(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oplink.status, NFS4_OK);
	found = lookup_file("link-ordinary");
	ck_assert_ptr_eq(found, source);
	inode_active_put(found);
	ck_assert_int_eq(vfs_remove(test_root, "link-ordinary", &test_ap, NULL,
				    NULL),
			 0);
	ck_assert_int_eq(vfs_remove(test_root, "link-chunk-source", &test_ap,
				    NULL, NULL),
			 0);
	inode_active_put(source);
	free(control);
}
END_TEST

START_TEST(test_proxy_link_reaches_metadata_forwarding_with_chunk_source)
{
	static const uint8_t root_fh[] = { 0x11 };
	static const uint8_t source_fh[] = { 0x22 };
	struct inode *source = create_file("proxy-link-source");
	struct ps_sb_binding *binding;
	nfs_argop4 arg = { .argop = OP_LINK };
	nfs_resop4 result = { .resop = OP_LINK };
	COMPOUND4args args = {
		.argarray = { .argarray_len = 1, .argarray_val = &arg },
	};
	COMPOUND4res response = {
		.resarray = { .resarray_len = 1, .resarray_val = &result },
	};
	struct compound compound = {
		.c_curr_op = 0,
		.c_inode = test_root,
		.c_curr_sb = test_sb,
		.c_saved_sb = test_sb,
		.c_args = &args,
		.c_res = &response,
		.c_ap = test_ap,
	};
	uint64_t nlink =
		atomic_load_explicit(&source->i_nlink, memory_order_acquire);
	uint64_t changeid = atomic_load_explicit(&test_root->i_changeid,
						 memory_order_acquire);

	binding = ps_sb_binding_alloc(UINT32_MAX, root_fh, sizeof(root_fh));
	ck_assert_ptr_nonnull(binding);
	super_block_set_proxy_binding(test_sb, binding, ps_sb_binding_free_cb);
	ck_assert_int_eq(ps_inode_set_upstream_fh(source, source_fh,
						  sizeof(source_fh)),
			 0);
	source->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
				INODE_IS_CHUNKED_DATA_FILE;
	compound.c_curr_nfh.nfh_sb = test_sb->sb_id;
	compound.c_curr_nfh.nfh_ino = test_root->i_ino;
	compound.c_saved_nfh.nfh_sb = test_sb->sb_id;
	compound.c_saved_nfh.nfh_ino = source->i_ino;
	arg.nfs_argop4_u.oplink.newname.utf8string_val = "proxy-link-new";
	arg.nfs_argop4_u.oplink.newname.utf8string_len =
		strlen("proxy-link-new");

	/* No listener is registered: reaching forwarding returns DELAY. */
	ck_assert_uint_eq(nfs4_op_link(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oplink.status, NFS4ERR_DELAY);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "proxy-link-new"));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);

	free(source->i_storage_private);
	source->i_storage_private = NULL;
	super_block_set_proxy_binding(test_sb, NULL, NULL);
	ck_assert_int_eq(vfs_remove(test_root, "proxy-link-source", &test_ap,
				    NULL, NULL),
			 0);
	inode_active_put(source);
}
END_TEST

START_TEST(test_remove_delays_assigned_target)
{
	struct inode *target = create_file("remove-assigned");
	struct inode *found;
	nfs_argop4 arg = { .argop = OP_REMOVE };
	nfs_resop4 result = { .resop = OP_REMOVE };
	COMPOUND4args args = {
		.argarray = { .argarray_len = 1, .argarray_val = &arg },
	};
	COMPOUND4res response = {
		.resarray = { .resarray_len = 1, .resarray_val = &result },
	};
	struct compound compound = {
		.c_curr_op = 0,
		.c_inode = test_root,
		.c_curr_sb = test_sb,
		.c_args = &args,
		.c_res = &response,
		.c_ap = test_ap,
	};
	uint64_t changeid = atomic_load_explicit(&test_root->i_changeid,
						 memory_order_acquire);

	compound.c_curr_nfh.nfh_sb = test_sb->sb_id;
	compound.c_curr_nfh.nfh_ino = test_root->i_ino;
	arg.nfs_argop4_u.opremove.target.utf8string_val = "remove-assigned";
	arg.nfs_argop4_u.opremove.target.utf8string_len =
		strlen("remove-assigned");
	target->i_layout_barrier.active = true;

	ck_assert_uint_eq(nfs4_op_remove(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.opremove.status, NFS4ERR_DELAY);
	ck_assert(nfs4_error_valid_for_op(OP_REMOVE,
					  result.nfs_resop4_u.opremove.status));
	ck_assert_uint_eq(atomic_load_explicit(&target->i_nlink,
					       memory_order_acquire),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);
	found = lookup_file("remove-assigned");
	ck_assert_ptr_eq(found, target);
	inode_active_put(found);

	target->i_layout_barrier.active = false;
	ck_assert_uint_eq(nfs4_op_remove(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.opremove.status, NFS4_OK);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "remove-assigned"));
	inode_active_put(target);
}
END_TEST

START_TEST(test_remove_refuses_known_chunk_target)
{
	struct inode *target = create_file("remove-chunk-target");
	struct nfs4_client *control = calloc(1, sizeof(*control));
	nfs_argop4 arg = { .argop = OP_REMOVE };
	nfs_resop4 result = { .resop = OP_REMOVE };
	COMPOUND4args args = {
		.argarray = { .argarray_len = 1, .argarray_val = &arg },
	};
	COMPOUND4res response = {
		.resarray = { .resarray_len = 1, .resarray_val = &result },
	};
	struct compound compound = {
		.c_curr_op = 0,
		.c_inode = test_root,
		.c_curr_sb = test_sb,
		.c_args = &args,
		.c_res = &response,
		.c_ap = test_ap,
	};
	struct inode *found;
	uint64_t nlink, changeid;

	ck_assert_ptr_nonnull(control);
	compound.c_curr_nfh.nfh_sb = test_sb->sb_id;
	compound.c_curr_nfh.nfh_ino = test_root->i_ino;
	arg.nfs_argop4_u.opremove.target.utf8string_val = "remove-chunk-target";
	arg.nfs_argop4_u.opremove.target.utf8string_len =
		strlen("remove-chunk-target");
	target->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
				INODE_IS_CHUNKED_DATA_FILE;
	ck_assert_int_eq(inode_chunked_state(target), INODE_CHUNKED_YES);
	nlink = atomic_load_explicit(&target->i_nlink, memory_order_acquire);
	changeid = atomic_load_explicit(&test_root->i_changeid,
					memory_order_acquire);
	ck_assert_int_eq(vfs_remove_expected_reject_chunked(
				 test_root, "remove-chunk-target", target,
				 &test_ap, NULL, NULL),
			 -ENOTSUP);
	found = lookup_file("remove-chunk-target");
	ck_assert_ptr_eq(found, target);
	inode_active_put(found);
	ck_assert_uint_eq(atomic_load_explicit(&target->i_nlink,
					       memory_order_acquire),
			  nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);
	ck_assert_uint_eq(nfs4_op_remove(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.opremove.status, NFS4ERR_NOTSUPP);
	ck_assert(nfs4_error_valid_for_op(OP_REMOVE,
					  result.nfs_resop4_u.opremove.status));
	found = lookup_file("remove-chunk-target");
	ck_assert_ptr_eq(found, target);
	inode_active_put(found);
	ck_assert_uint_eq(atomic_load_explicit(&target->i_nlink,
					       memory_order_acquire),
			  nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);

	control->nc_exchgid_flags = EXCHGID4_FLAG_USE_PNFS_MDS;
	compound.c_nfs4_client = control;
	ck_assert_uint_eq(nfs4_op_remove(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.opremove.status, NFS4_OK);
	ck_assert_ptr_null(
		inode_name_get_inode(test_root, "remove-chunk-target"));
	inode_active_put(target);
	free(control);
}
END_TEST

START_TEST(test_rename_rejects_assigned_destination)
{
	struct inode *source = create_file("rename-source");
	struct inode *destination = create_file("rename-destination");
	struct inode *found;
	nfs_argop4 arg = { .argop = OP_RENAME };
	nfs_resop4 result = { .resop = OP_RENAME };
	COMPOUND4args args = {
		.argarray = { .argarray_len = 1, .argarray_val = &arg },
	};
	COMPOUND4res response = {
		.resarray = { .resarray_len = 1, .resarray_val = &result },
	};
	struct compound compound = {
		.c_curr_op = 0,
		.c_inode = test_root,
		.c_curr_sb = test_sb,
		.c_saved_sb = test_sb,
		.c_args = &args,
		.c_res = &response,
		.c_ap = test_ap,
	};
	uint64_t source_nlink =
		atomic_load_explicit(&source->i_nlink, memory_order_acquire);
	uint64_t destination_nlink = atomic_load_explicit(&destination->i_nlink,
							  memory_order_acquire);
	uint64_t changeid = atomic_load_explicit(&test_root->i_changeid,
						 memory_order_acquire);

	compound.c_curr_nfh.nfh_sb = test_sb->sb_id;
	compound.c_curr_nfh.nfh_ino = test_root->i_ino;
	compound.c_saved_nfh = compound.c_curr_nfh;
	arg.nfs_argop4_u.oprename.oldname.utf8string_val = "rename-source";
	arg.nfs_argop4_u.oprename.oldname.utf8string_len =
		strlen("rename-source");
	arg.nfs_argop4_u.oprename.newname.utf8string_val = "rename-destination";
	arg.nfs_argop4_u.oprename.newname.utf8string_len =
		strlen("rename-destination");
	destination->i_layout_barrier.active = true;

	ck_assert_uint_eq(nfs4_op_rename(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oprename.status, NFS4ERR_DELAY);
	ck_assert(nfs4_error_valid_for_op(OP_RENAME,
					  result.nfs_resop4_u.oprename.status));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  source_nlink);
	ck_assert_uint_eq(atomic_load_explicit(&destination->i_nlink,
					       memory_order_acquire),
			  destination_nlink);
	ck_assert_uint_eq(atomic_load_explicit(&test_root->i_changeid,
					       memory_order_acquire),
			  changeid);
	found = lookup_file("rename-source");
	ck_assert_ptr_eq(found, source);
	inode_active_put(found);
	found = lookup_file("rename-destination");
	ck_assert_ptr_eq(found, destination);
	inode_active_put(found);

	destination->i_layout_barrier.active = false;
	ck_assert_uint_eq(nfs4_op_rename(&compound), 0);
	ck_assert_int_eq(result.nfs_resop4_u.oprename.status, NFS4_OK);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "rename-source"));
	found = lookup_file("rename-destination");
	ck_assert_ptr_eq(found, source);
	inode_active_put(found);
	ck_assert_int_eq(vfs_remove(test_root, "rename-destination", &test_ap,
				    NULL, NULL),
			 0);
	inode_active_put(destination);
	inode_active_put(source);
}
END_TEST

START_TEST(test_quarantined_file_refuses_name_mutations)
{
	struct inode *source = create_file("q-source");
	struct inode *destination = create_file("q-destination");
	struct inode *found;
	uint64_t source_nlink =
		atomic_load_explicit(&source->i_nlink, memory_order_acquire);

	atomic_store_explicit(&source->i_chunk_class_quarantined, true,
			      memory_order_release);
	ck_assert_int_eq(
		vfs_remove(test_root, "q-source", &test_ap, NULL, NULL), -EIO);
	ck_assert_int_eq(vfs_link(source, test_root, "q-link", &test_ap), -EIO);
	ck_assert_int_eq(vfs_rename(test_root, "q-source", test_root, "q-moved",
				    &test_ap, NULL, NULL, NULL, NULL),
			 -EIO);
	found = lookup_file("q-source");
	ck_assert_ptr_eq(found, source);
	inode_active_put(found);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "q-link"));
	ck_assert_ptr_null(inode_name_get_inode(test_root, "q-moved"));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  source_nlink);

	atomic_store_explicit(&source->i_chunk_class_quarantined, false,
			      memory_order_release);
	atomic_store_explicit(&destination->i_chunk_class_quarantined, true,
			      memory_order_release);
	ck_assert_int_eq(vfs_rename(test_root, "q-source", test_root,
				    "q-destination", &test_ap, NULL, NULL, NULL,
				    NULL),
			 -EIO);
	found = lookup_file("q-destination");
	ck_assert_ptr_eq(found, destination);
	inode_active_put(found);

	/* Causal controls: normal link, rename and remove still operate. */
	atomic_store_explicit(&destination->i_chunk_class_quarantined, false,
			      memory_order_release);
	ck_assert(inode_class_admission_close(source));
	ck_assert_int_eq(vfs_remove(test_root, "q-source", &test_ap, NULL,
				    NULL),
			 -EAGAIN);
	ck_assert_int_eq(vfs_link(source, test_root, "q-link", &test_ap),
			 -EAGAIN);
	ck_assert_int_eq(vfs_rename(test_root, "q-source", test_root, "q-moved",
				    &test_ap, NULL, NULL, NULL, NULL),
			 -EAGAIN);
	ck_assert_ptr_null(inode_name_get_inode(test_root, "q-link"));
	ck_assert_ptr_null(inode_name_get_inode(test_root, "q-moved"));
	ck_assert_uint_eq(atomic_load_explicit(&source->i_nlink,
					       memory_order_acquire),
			  source_nlink);
	inode_class_admission_drain(source);
	ck_assert(inode_class_admission_open(source));

	ck_assert(inode_class_admission_close(destination));
	ck_assert_int_eq(vfs_rename(test_root, "q-source", test_root,
				    "q-destination", &test_ap, NULL, NULL, NULL,
				    NULL),
			 -EAGAIN);
	found = lookup_file("q-destination");
	ck_assert_ptr_eq(found, destination);
	inode_active_put(found);
	inode_class_admission_drain(destination);
	ck_assert(inode_class_admission_open(destination));

	/* Open admission restores the existing ordinary namespace controls. */
	ck_assert_int_eq(vfs_link(source, test_root, "q-link", &test_ap), 0);
	ck_assert_int_eq(vfs_remove(test_root, "q-link", &test_ap, NULL, NULL),
			 0);
	ck_assert_int_eq(vfs_rename(test_root, "q-source", test_root, "q-moved",
				    &test_ap, NULL, NULL, NULL, NULL),
			 0);
	ck_assert_int_eq(vfs_remove(test_root, "q-moved", &test_ap, NULL, NULL),
			 0);
	ck_assert_int_eq(vfs_remove(test_root, "q-destination", &test_ap, NULL,
				    NULL),
			 0);
	inode_active_put(destination);
	inode_active_put(source);
}
END_TEST

static Suite *namespace_layout_guard_suite(void)
{
	Suite *suite = suite_create("namespace layout guard");
	TCase *test = tcase_create("identity");

	tcase_add_checked_fixture(test, setup, teardown);
	tcase_add_test(test, test_remove_rejects_rebound_name);
	tcase_add_test(test, test_remove_delays_assigned_target);
	tcase_add_test(test, test_remove_refuses_known_chunk_target);
	tcase_add_test(test, test_rename_rejects_assigned_destination);
	tcase_add_test(test, test_link_refuses_known_chunk_saved_source);
	tcase_add_test(test, test_quarantined_file_refuses_name_mutations);
	tcase_add_test(
		test,
		test_proxy_link_reaches_metadata_forwarding_with_chunk_source);
	suite_add_tcase(suite, test);
	return suite;
}

int main(void)
{
	return nfs4_test_run(namespace_layout_guard_suite());
}
