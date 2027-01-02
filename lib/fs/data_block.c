/*
 * SPDX-FileCopyrightText: 2023 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/types.h>
#include "reffs/rcu.h"
#include "reffs/backend.h"
#include "reffs/data_block.h"
#include "reffs/inode.h"
#include "reffs/log.h"
#include "reffs/super_block.h"

struct rcu_head;

static void data_block_free_rcu(struct rcu_head *rcu)
{
	struct data_block *db =
		caa_container_of(rcu, struct data_block, db_rcu);

	free(db);
}

static void data_block_release(struct urcu_ref *ref)
{
	struct data_block *db =
		caa_container_of(ref, struct data_block, db_ref);

	if (db->db_ops && db->db_ops->db_free)
		db->db_ops->db_free(db);

	call_rcu(&db->db_rcu, data_block_free_rcu);
}

struct data_block *data_block_alloc_with_error(struct inode *inode,
					       const char *buffer, size_t size,
					       off_t offset, int *error)
{
	struct data_block *db;
	struct super_block *sb = inode->i_sb;

	if (error)
		*error = 0;
	db = calloc(1, sizeof(*db));
	if (!db) {
		LOG("Could not alloc a db");
		if (error)
			*error = -ENOMEM;
		return NULL;
	}

	db->db_size = offset + size;
	db->db_ops = sb->sb_ops;

	if (db->db_ops && db->db_ops->db_alloc) {
		int ret = db->db_ops->db_alloc(db, inode, buffer, size, offset);
		if (ret != 0) {
			free(db);
			if (error)
				*error = ret < 0 ? ret : -EIO;
			return NULL;
		}
	}

	pthread_mutex_init(&db->db_lock, NULL);
	urcu_ref_init(&db->db_ref);

	return db;
}

struct data_block *data_block_alloc(struct inode *inode, const char *buffer,
				    size_t size, off_t offset)
{
	return data_block_alloc_with_error(inode, buffer, size, offset, NULL);
}

struct data_block *data_block_get(struct data_block *db)
{
	if (!db)
		return NULL;

	if (!urcu_ref_get_unless_zero(&db->db_ref))
		return NULL;

	return db;
}

void data_block_put(struct data_block *db)
{
	if (!db)
		return;

	urcu_ref_put(&db->db_ref, data_block_release);
}

ssize_t data_block_read(struct data_block *db, char *buffer, size_t size,
			off_t offset)
{
	if (!db)
		return -EINVAL;

	if (db->db_ops && db->db_ops->db_read)
		return db->db_ops->db_read(db, buffer, size, offset);

	return -ENOSYS;
}

ssize_t data_block_write(struct data_block *db, const char *buffer, size_t size,
			 off_t offset)
{
	if (!db)
		return -EINVAL;

	if (db->db_ops && db->db_ops->db_write)
		return db->db_ops->db_write(db, buffer, size, offset);

	return -ENOSYS;
}

ssize_t data_block_resize(struct data_block *db, size_t size)
{
	if (!db)
		return 0;

	if (db->db_ops && db->db_ops->db_resize)
		return db->db_ops->db_resize(db, size);

	return db->db_size;
}

size_t data_block_get_size(struct data_block *db)
{
	if (!db)
		return 0;

	if (db->db_ops && db->db_ops->db_get_size)
		return db->db_ops->db_get_size(db);

	return db->db_size;
}

int data_block_get_fd(struct data_block *db)
{
	if (db && db->db_ops && db->db_ops->db_get_fd)
		return db->db_ops->db_get_fd(db);
	return -1;
}

int data_block_sync(struct data_block *db)
{
	if (!db)
		return -EINVAL;
	if (!db->db_ops || !db->db_ops->db_sync)
		return -EOPNOTSUPP;
	return db->db_ops->db_sync(db);
}
