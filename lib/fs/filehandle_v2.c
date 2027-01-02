/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/filehandle_v2.h"

enum { PREFIX_LEN = REFFS_FILEHANDLE_V2_LEN - SHA256_DIGEST_LENGTH };
static const uint8_t magic[8] = { 'R', 'F', 'F', 'H', 'N', 'D', 'L', '2' };
static const uint8_t domain[] = "REFFS-FH-V2"; /* omit terminating NUL */

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;
	for (unsigned i = 0; i < 8; i++)
		value = (value << 8) | p[i];
	return value;
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (56 - 8 * i));
}

static bool nonzero(const uint8_t *p, size_t n)
{
	uint8_t any = 0;
	for (size_t i = 0; i < n; i++)
		any |= p[i];
	return any != 0;
}

static bool handle_valid(const struct reffs_filehandle_v2 *h)
{
	return nonzero(h->store_id, sizeof(h->store_id)) &&
	       nonzero(h->filesystem_id, sizeof(h->filesystem_id)) &&
	       nonzero(h->birth_id, sizeof(h->birth_id)) && h->superblock_no &&
	       h->inode_no;
}

static int digest_prefix(const uint8_t *prefix, uint8_t digest[32])
{
	uint8_t input[sizeof(domain) - 1 + PREFIX_LEN];
	memcpy(input, domain, sizeof(domain) - 1);
	memcpy(input + sizeof(domain) - 1, prefix, PREFIX_LEN);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_filehandle_v2_encode(const struct reffs_filehandle_v2 *handle,
			       uint8_t *out, size_t capacity, size_t *written)
{
	if (!handle || !out || !written || !handle_valid(handle))
		return -EINVAL;
	if (capacity < REFFS_FILEHANDLE_V2_LEN)
		return -ENOSPC;
	uint8_t bytes[REFFS_FILEHANDLE_V2_LEN] = { 0 };
	memcpy(bytes, magic, sizeof(magic));
	bytes[9] = 2; /* version, big-endian u16 */
	bytes[11] = REFFS_FILEHANDLE_V2_LEN; /* length, big-endian u16 */
	memcpy(bytes + 16, handle->store_id, 16);
	memcpy(bytes + 32, handle->filesystem_id, 16);
	memcpy(bytes + 48, handle->birth_id, 16);
	put_u64(bytes + 64, handle->superblock_no);
	put_u64(bytes + 72, handle->inode_no);
	int ret = digest_prefix(bytes, bytes + PREFIX_LEN);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	*written = sizeof(bytes);
	return 0;
}

int reffs_filehandle_v2_decode(const uint8_t *bytes, size_t length,
			       struct reffs_filehandle_v2 *handle)
{
	if (!bytes || !handle || length != REFFS_FILEHANDLE_V2_LEN)
		return -EINVAL;
	if (memcmp(bytes, magic, sizeof(magic)) || bytes[8] || bytes[9] != 2 ||
	    bytes[10] || bytes[11] != REFFS_FILEHANDLE_V2_LEN || bytes[12] ||
	    bytes[13] || bytes[14] || bytes[15])
		return -EBADMSG;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	int ret = digest_prefix(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + PREFIX_LEN, sizeof(digest)))
		return -EBADMSG;
	struct reffs_filehandle_v2 tmp = { 0 };
	memcpy(tmp.store_id, bytes + 16, 16);
	memcpy(tmp.filesystem_id, bytes + 32, 16);
	memcpy(tmp.birth_id, bytes + 48, 16);
	tmp.superblock_no = get_u64(bytes + 64);
	tmp.inode_no = get_u64(bytes + 72);
	if (!handle_valid(&tmp))
		return -EBADMSG;
	*handle = tmp;
	return 0;
}
