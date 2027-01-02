/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include <check.h>

#include "reffs/v4_rocksdb_cold_tree.h"

struct fixture {
	struct reffs_v4_rocksdb_binding ns;
	struct reffs_v4_rocksdb_sb_binding sb;
	struct reffs_v4_rocksdb_cold_node nodes[3];
	struct reffs_v4_rocksdb_edge_member edges[2];
};

static void ids(uint8_t out[16], unsigned int base)
{
	for (unsigned int i = 0; i < 16; i++)
		out[i] = base + i;
}

static void set_edge(struct fixture *f, size_t pos, size_t parent, size_t child,
		     uint64_t cookie, const char *name)
{
	struct reffs_v4_rocksdb_edge_member *m = &f->edges[pos];
	const struct reffs_v4_rocksdb_birth_index *p = &f->nodes[parent].index;
	const struct reffs_v4_rocksdb_birth_index *c = &f->nodes[child].index;

	memset(m, 0, sizeof(*m));
	m->child = *c;
	memcpy(m->edge.store_id, f->ns.store_id, 16);
	memcpy(m->edge.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(m->edge.parent_birth_id, p->birth_id, 16);
	memcpy(m->edge.child_birth_id, c->birth_id, 16);
	m->edge.parent_inode_no = p->inode_no;
	m->edge.child_inode_no = c->inode_no;
	m->edge.cookie = cookie;
	m->edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	m->edge.name_len = strlen(name);
	memcpy(m->edge.name, name, m->edge.name_len);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(p->birth_id, cookie,
							  m->key),
			 0);
}

static void init(struct fixture *f)
{
	memset(f, 0, sizeof(*f));
	ids(f->ns.store_id, 1);
	ids(f->ns.root_sb_id, 0x21);
	ids(f->ns.state_id, 0x61);
	f->ns.revision = f->ns.boot_incarnation = 1;
	f->ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(f->sb.store_id, f->ns.store_id, 16);
	memcpy(f->sb.state_id, f->ns.state_id, 16);
	memcpy(f->sb.sb_uuid, f->ns.root_sb_id, 16);
	f->sb.sb_id = f->sb.revision = 1;
	for (size_t i = 0; i < 3; i++) {
		struct reffs_v4_rocksdb_cold_node *n = &f->nodes[i];

		memcpy(n->index.store_id, f->ns.store_id, 16);
		memcpy(n->index.sb_uuid, f->sb.sb_uuid, 16);
		ids(n->index.birth_id, 0x41 + i * 0x20);
		n->index.sb_id = 1;
		n->index.inode_no = 7 + i * 2;
		n->index.allocation_serial = i + 1;
		n->index.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
		memcpy(n->birth.store_id, f->ns.store_id, 16);
		memcpy(n->birth.sb_uuid, f->sb.sb_uuid, 16);
		memcpy(n->birth.birth_id, n->index.birth_id, 16);
		n->birth.sb_id = 1;
		n->birth.inode_no = n->index.inode_no;
		n->birth.revision = 1;
		n->birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	}
	memcpy(f->sb.selected_root_id, f->nodes[0].index.birth_id, 16);
	f->nodes[0].kind = REFFS_V4_ROCKSDB_COLD_ROOT;
	memcpy(f->nodes[0].inode.root.store_id, f->ns.store_id, 16);
	memcpy(f->nodes[0].inode.root.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(f->nodes[0].inode.root.birth_id, f->nodes[0].index.birth_id, 16);
	f->nodes[0].inode.root.inode_no = 7;
	f->nodes[0].inode.root.revision = 1;
	f->nodes[0].inode.root.mode = S_IFDIR | 0750;
	f->nodes[0].inode.root.nlink = 2;
	f->nodes[0].inode.root.phase = REFFS_V4_ROCKSDB_ROOT_ENABLED;
	f->nodes[1].kind = REFFS_V4_ROCKSDB_COLD_DIRECTORY;
	memcpy(f->nodes[1].inode.directory.store_id, f->ns.store_id, 16);
	memcpy(f->nodes[1].inode.directory.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(f->nodes[1].inode.directory.birth_id, f->nodes[1].index.birth_id,
	       16);
	memcpy(f->nodes[1].inode.directory.parent_birth_id,
	       f->nodes[0].index.birth_id, 16);
	f->nodes[1].inode.directory.inode_no = 9;
	f->nodes[1].inode.directory.revision = 1;
	f->nodes[1].inode.directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	f->nodes[1].inode.directory.metadata.mode = S_IFDIR | 0750;
	f->nodes[1].inode.directory.metadata.nlink = 2;
	f->nodes[1].inode.directory.metadata.parent_ino = 7;
	f->nodes[2].kind = REFFS_V4_ROCKSDB_COLD_FILE;
	memcpy(f->nodes[2].inode.file.store_id, f->ns.store_id, 16);
	memcpy(f->nodes[2].inode.file.super_id, f->sb.sb_uuid, 16);
	memcpy(f->nodes[2].inode.file.file_id, f->nodes[2].index.birth_id, 16);
	f->nodes[2].inode.file.inode_no = 11;
	f->nodes[2].inode.file.revision = 1;
	f->nodes[2].inode.file.phase = REFFS_V4_INODE_ENABLED;
	f->nodes[2].inode.file.metadata.mode = S_IFREG | 0640;
	f->nodes[2].inode.file.metadata.nlink = 1;
	f->nodes[2].inode.file.metadata.parent_ino = 9;
	set_edge(f, 0, 0, 1, 4, "dir");
	set_edge(f, 1, 1, 2, 5, "file");
}

static void refuses(struct fixture *f, size_t nodes, size_t edges)
{
	size_t checked = 0x1234;

	ck_assert_int_ne(
		reffs_v4_rocksdb_cold_tree_join(&f->ns, &f->sb, f->nodes, nodes,
						f->edges, edges, &checked),
		0);
	ck_assert_uint_eq(checked, 0x1234);
}

START_TEST(test_nested_tree_and_root_only)
{
	struct fixture f;
	size_t checked = 0;

	init(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_cold_tree_join(&f.ns, &f.sb, f.nodes,
							 3, f.edges, 2,
							 &checked),
			 0);
	ck_assert_uint_eq(checked, 3);
	checked = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_cold_tree_join(&f.ns, &f.sb, f.nodes,
							 1, NULL, 0, &checked),
			 0);
	ck_assert_uint_eq(checked, 1);
}
END_TEST

START_TEST(test_missing_extra_duplicate_and_identity)
{
	struct fixture f;

	init(&f);
	refuses(&f, 2, 2); /* Missing indexed node violates cardinality. */
	f.edges[1].edge.child_birth_id[0] ^= 1;
	refuses(&f, 3, 2); /* Full cardinality, unknown child identity. */
	init(&f);
	refuses(&f, 3, 1); /* Extra indexed node violates cardinality. */
	refuses(&f, REFFS_V4_ROCKSDB_COLD_TREE_MAX_NODES + 1, 0);
	init(&f);
	f.edges[1] = f.edges[0];
	refuses(&f, 3, 2); /* Two edges target the same child. */
	init(&f);
	f.nodes[2].birth.birth_id[0] ^= 1;
	refuses(&f, 3, 2);
	init(&f);
	f.nodes[1].index.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	refuses(&f, 3, 2);
	init(&f);
	f.edges[1].edge.phase = REFFS_V4_ROCKSDB_EDGE_PREPARING;
	refuses(&f, 3, 2);
	init(&f);
	f.nodes[2].inode.file.metadata.parent_ino = 7;
	refuses(&f, 3, 2);
}
END_TEST

START_TEST(test_cycle_and_sibling_conflicts)
{
	struct fixture f;
	struct reffs_v4_rocksdb_directory_inode *d;
	size_t checked = 0;

	init(&f);
	/* Both non-root directories have valid reciprocal parent identities,
	 * but neither is reachable from the selected root. */
	f.nodes[2].kind = REFFS_V4_ROCKSDB_COLD_DIRECTORY;
	d = &f.nodes[2].inode.directory;
	memset(d, 0, sizeof(*d));
	memcpy(d->store_id, f.ns.store_id, 16);
	memcpy(d->sb_uuid, f.sb.sb_uuid, 16);
	memcpy(d->birth_id, f.nodes[2].index.birth_id, 16);
	memcpy(d->parent_birth_id, f.nodes[1].index.birth_id, 16);
	d->inode_no = 11;
	d->revision = 1;
	d->phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	d->metadata.mode = S_IFDIR | 0750;
	d->metadata.nlink = 2;
	d->metadata.parent_ino = 9;
	memcpy(f.nodes[1].inode.directory.parent_birth_id,
	       f.nodes[2].index.birth_id, 16);
	f.nodes[1].inode.directory.metadata.parent_ino = 11;
	set_edge(&f, 0, 2, 1, 4, "back");
	set_edge(&f, 1, 1, 2, 5, "forward");
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_join(
				 &f.ns, &f.sb, &f.nodes[2].index,
				 &f.nodes[1].index, f.edges[0].key,
				 &f.edges[0].edge, &f.nodes[1].inode.directory),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_join(
				 &f.ns, &f.sb, &f.nodes[1].index,
				 &f.nodes[2].index, f.edges[1].key,
				 &f.edges[1].edge, &f.nodes[2].inode.directory),
			 0);
	refuses(&f, 3, 2);
	/* Make two siblings of root, then duplicate their cookie and name. */
	init(&f);
	f.nodes[2].inode.file.metadata.parent_ino = 7;
	set_edge(&f, 1, 0, 2, 5, "file");
	ck_assert_int_eq(reffs_v4_rocksdb_cold_tree_join(&f.ns, &f.sb, f.nodes,
							 3, f.edges, 2,
							 &checked),
			 0);
	ck_assert_uint_eq(checked, 3);
	set_edge(&f, 1, 0, 2, 4, "file");
	refuses(&f, 3, 2);
	set_edge(&f, 1, 0, 2, 5, "dir");
	refuses(&f, 3, 2);
}
END_TEST

START_TEST(test_root_v2_direct_directory_count)
{
	struct fixture f;
	struct reffs_v4_rocksdb_directory_inode *root;
	size_t checked = 0;

	init(&f);
	f.nodes[0].kind = REFFS_V4_ROCKSDB_COLD_ROOT_V2;
	memset(&f.nodes[0].inode, 0, sizeof(f.nodes[0].inode));
	root = &f.nodes[0].inode.root_v2.inode;
	memcpy(root->store_id, f.ns.store_id, 16);
	memcpy(root->sb_uuid, f.sb.sb_uuid, 16);
	memcpy(root->birth_id, f.nodes[0].index.birth_id, 16);
	memcpy(root->parent_birth_id, root->birth_id, 16);
	root->inode_no = f.nodes[0].index.inode_no;
	root->revision = f.nodes[0].birth.revision;
	root->phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	root->metadata.mode = S_IFDIR | 0750;
	root->metadata.nlink = 3;
	root->metadata.parent_ino = root->inode_no;
	root->metadata.changeid = 2;
	ck_assert_int_eq(reffs_v4_rocksdb_cold_tree_join(&f.ns, &f.sb, f.nodes,
							 3, f.edges, 2,
							 &checked),
			 0);
	ck_assert_uint_eq(checked, 3);
	root->metadata.nlink = 2;
	refuses(&f, 3, 2);
	root->metadata.nlink = 4;
	refuses(&f, 3, 2);
	root->metadata.nlink = 3;
	root->parent_birth_id[0] ^= 1;
	refuses(&f, 3, 2);
	root->parent_birth_id[0] ^= 1;
	f.nodes[1].inode.directory.metadata.nlink = 3;
	refuses(&f, 3, 2);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_rocksdb_cold_tree");
	TCase *tc = tcase_create("tree");
	SRunner *runner = srunner_create(suite);
	int failures;

	tcase_add_test(tc, test_nested_tree_and_root_only);
	tcase_add_test(tc, test_missing_extra_duplicate_and_identity);
	tcase_add_test(tc, test_cycle_and_sibling_conflicts);
	tcase_add_test(tc, test_root_v2_direct_directory_count);
	suite_add_tcase(suite, tc);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
