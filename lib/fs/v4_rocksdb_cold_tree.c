/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "reffs/v4_rocksdb_cold_tree.h"

static bool same_index(const struct reffs_v4_rocksdb_birth_index *a,
		       const struct reffs_v4_rocksdb_birth_index *b)
{
	return !memcmp(a->store_id, b->store_id, 16) &&
	       !memcmp(a->sb_uuid, b->sb_uuid, 16) &&
	       !memcmp(a->birth_id, b->birth_id, 16) && a->sb_id == b->sb_id &&
	       a->inode_no == b->inode_no &&
	       a->allocation_serial == b->allocation_serial &&
	       a->phase == b->phase;
}

static size_t find_birth(const struct reffs_v4_rocksdb_cold_node *nodes,
			 size_t count, const uint8_t birth_id[16])
{
	for (size_t i = 0; i < count; i++)
		if (!memcmp(nodes[i].index.birth_id, birth_id, 16))
			return i;
	return count;
}

static int
validate_node(const struct reffs_v4_rocksdb_binding *namespace_record,
	      const struct reffs_v4_rocksdb_sb_binding *sb_record,
	      const struct reffs_v4_rocksdb_cold_node *node)
{
	uint8_t encoded_index[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t encoded_inode[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint64_t revision;
	size_t written = 0;
	int ret;

	ret = reffs_v4_rocksdb_birth_index_encode(&node->index, encoded_index);
	if (ret || node->index.phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED)
		return -EBADMSG;
	ret = reffs_v4_rocksdb_birth_join(namespace_record, sb_record,
					  node->index.sb_id,
					  node->index.sb_uuid,
					  node->index.inode_no,
					  node->index.birth_id, &node->birth);
	if (ret || node->birth.phase != REFFS_V4_ROCKSDB_BIRTH_ENABLED)
		return -EBADMSG;
	switch (node->kind) {
	case REFFS_V4_ROCKSDB_COLD_ROOT:
		ret = reffs_v4_rocksdb_root_inode_encode(&node->inode.root,
							 encoded_inode);
		if (ret)
			return -EBADMSG;
		ret = reffs_v4_rocksdb_root_inode_join(namespace_record,
						       sb_record, &node->index,
						       &node->inode.root);
		if (ret ||
		    node->inode.root.phase != REFFS_V4_ROCKSDB_ROOT_ENABLED)
			return -EBADMSG;
		revision = node->inode.root.revision;
		break;
	case REFFS_V4_ROCKSDB_COLD_ROOT_V2:
		ret = reffs_v4_rocksdb_root_inode_v2_encode(
			&node->inode.root_v2, encoded_inode,
			sizeof(encoded_inode), &written);
		if (ret)
			return -EBADMSG;
		ret = reffs_v4_rocksdb_root_inode_v2_join(namespace_record,
							  sb_record,
							  &node->index,
							  &node->inode.root_v2);
		if (ret)
			return -EBADMSG;
		revision = node->inode.root_v2.inode.revision;
		break;
	case REFFS_V4_ROCKSDB_COLD_DIRECTORY:
		ret = reffs_v4_rocksdb_directory_inode_encode(
			&node->inode.directory, encoded_inode,
			sizeof(encoded_inode), &written);
		if (ret ||
		    node->inode.directory.phase != REFFS_V4_ROCKSDB_DIR_ENABLED)
			return -EBADMSG;
		revision = node->inode.directory.revision;
		break;
	case REFFS_V4_ROCKSDB_COLD_FILE:
		ret = reffs_v4_inode_encode(&node->inode.file, encoded_inode,
					    sizeof(encoded_inode), &written);
		if (ret || node->inode.file.phase != REFFS_V4_INODE_ENABLED)
			return -EBADMSG;
		ret = reffs_v4_rocksdb_birth_regular_file_join(
			namespace_record, sb_record, node->index.sb_id,
			node->index.sb_uuid, node->index.inode_no,
			node->index.birth_id, &node->birth, &node->inode.file);
		if (ret)
			return -EBADMSG;
		revision = node->inode.file.revision;
		break;
	default:
		return -EBADMSG;
	}
	return node->birth.revision == revision ? 0 : -EBADMSG;
}

int reffs_v4_rocksdb_cold_tree_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_cold_node *nodes, size_t node_count,
	const struct reffs_v4_rocksdb_edge_member *edges, size_t edge_count,
	size_t *validated_nodes)
{
	size_t parent_of[REFFS_V4_ROCKSDB_COLD_TREE_MAX_NODES];
	uint8_t encoded_edge[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	size_t written = 0;
	int ret;

	if (!namespace_record || !sb_record || !nodes || !validated_nodes ||
	    !node_count || node_count > REFFS_V4_ROCKSDB_COLD_TREE_MAX_NODES ||
	    edge_count != node_count - 1 || (edge_count && !edges))
		return -EINVAL;
	if ((nodes[0].kind != REFFS_V4_ROCKSDB_COLD_ROOT &&
	     nodes[0].kind != REFFS_V4_ROCKSDB_COLD_ROOT_V2) ||
	    memcmp(nodes[0].index.birth_id, sb_record->selected_root_id, 16))
		return -EBADMSG;
	for (size_t i = 0; i < node_count; i++) {
		parent_of[i] = node_count;
		if (i && (nodes[i].kind == REFFS_V4_ROCKSDB_COLD_ROOT ||
			  nodes[i].kind == REFFS_V4_ROCKSDB_COLD_ROOT_V2))
			return -EBADMSG;
		ret = validate_node(namespace_record, sb_record, &nodes[i]);
		if (ret)
			return ret;
		for (size_t j = 0; j < i; j++)
			if (!memcmp(nodes[i].index.birth_id,
				    nodes[j].index.birth_id, 16) ||
			    nodes[i].index.inode_no ==
				    nodes[j].index.inode_no ||
			    nodes[i].index.allocation_serial ==
				    nodes[j].index.allocation_serial)
				return -EBADMSG;
	}
	for (size_t i = 0; i < edge_count; i++) {
		const struct reffs_v4_rocksdb_edge_member *member = &edges[i];
		size_t parent, child;

		parent = find_birth(nodes, node_count,
				    member->edge.parent_birth_id);
		child = find_birth(nodes, node_count,
				   member->edge.child_birth_id);
		if (parent == node_count || child == node_count || !child ||
		    parent == child || parent_of[child] != node_count ||
		    nodes[parent].kind == REFFS_V4_ROCKSDB_COLD_FILE ||
		    !same_index(&member->child, &nodes[child].index) ||
		    member->edge.phase != REFFS_V4_ROCKSDB_EDGE_ENABLED)
			return -EBADMSG;
		ret = reffs_v4_rocksdb_edge_encode(&member->edge, encoded_edge,
						   sizeof(encoded_edge),
						   &written);
		if (ret)
			return -EBADMSG;
		ret = reffs_v4_rocksdb_edge_identity_join(
			namespace_record, sb_record, nodes[parent].index.sb_id,
			nodes[parent].index.sb_uuid,
			nodes[parent].index.inode_no,
			nodes[parent].index.birth_id, &nodes[child].index,
			member->key, sizeof(member->key), &member->edge);
		if (ret)
			return -EBADMSG;
		if (nodes[child].kind == REFFS_V4_ROCKSDB_COLD_DIRECTORY) {
			ret = reffs_v4_rocksdb_directory_inode_join(
				namespace_record, sb_record,
				&nodes[parent].index, &nodes[child].index,
				member->key, &member->edge,
				&nodes[child].inode.directory);
			if (ret)
				return -EBADMSG;
		} else if (nodes[child].inode.file.metadata.parent_ino !=
			   nodes[parent].index.inode_no) {
			return -EBADMSG;
		}
		for (size_t j = 0; j < i; j++) {
			const struct reffs_v4_rocksdb_edge *prior =
				&edges[j].edge;

			if (memcmp(prior->parent_birth_id,
				   member->edge.parent_birth_id, 16))
				continue;
			if (prior->cookie == member->edge.cookie ||
			    (prior->name_len == member->edge.name_len &&
			     !memcmp(prior->name, member->edge.name,
				     member->edge.name_len)))
				return -EBADMSG;
		}
		parent_of[child] = parent;
	}
	for (size_t i = 1; i < node_count; i++) {
		size_t current = i, depth = 0;

		if (parent_of[i] == node_count)
			return -EBADMSG;
		while (current && depth++ < node_count) {
			if (current >= node_count)
				return -EBADMSG;
			current = parent_of[current];
		}
		if (current || depth > node_count)
			return -EBADMSG;
	}
	/* Root V1 is a legacy identity-only fixture without changeid or a
	 * checked parent update. V2 and non-root directories can enforce the
	 * single-parent, no-hardlink prototype's direct-subdirectory count. */
	for (size_t i = 0; i < node_count; i++) {
		uint32_t expected_nlink = 2;
		uint32_t actual_nlink;

		if (nodes[i].kind == REFFS_V4_ROCKSDB_COLD_ROOT)
			continue;
		if (nodes[i].kind != REFFS_V4_ROCKSDB_COLD_ROOT_V2 &&
		    nodes[i].kind != REFFS_V4_ROCKSDB_COLD_DIRECTORY)
			continue;
		for (size_t child = 1; child < node_count; child++)
			if (parent_of[child] == i &&
			    nodes[child].kind ==
				    REFFS_V4_ROCKSDB_COLD_DIRECTORY)
				expected_nlink++;
		actual_nlink =
			nodes[i].kind == REFFS_V4_ROCKSDB_COLD_ROOT_V2 ?
				nodes[i].inode.root_v2.inode.metadata.nlink :
				nodes[i].inode.directory.metadata.nlink;
		if (actual_nlink != expected_nlink)
			return -EBADMSG;
	}
	*validated_nodes = node_count;
	return 0;
}
