/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_binding.h"

static const uint8_t binding_magic[8] = { 'R', '4', 'N', 'S', 'B', 'I', 'N', 'D' };
static const uint8_t binding_domain[] = "REFFS-V4-ROCKSDB-NAMESPACE";

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t combined = 0;

	for (unsigned int i = 0; i < 16; i++)
		combined |= id[i];
	return combined != 0;
}

static bool binding_valid(const struct reffs_v4_rocksdb_binding *record)
{
	return nonzero_id(record->store_id) &&
	       nonzero_id(record->state_id) &&
	       nonzero_id(record->root_sb_id) &&
	       record->revision && record->boot_incarnation &&
	       (record->phase == REFFS_V4_ROCKSDB_PREPARING ||
		record->phase == REFFS_V4_ROCKSDB_ENABLED);
}

static void put_u16(uint8_t *dst, uint16_t value)
{
	dst[0] = (uint8_t)(value >> 8);
	dst[1] = (uint8_t)value;
}

static void put_u32(uint8_t *dst, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		dst[i] = (uint8_t)(value >> (24 - i * 8));
}

static void put_u64(uint8_t *dst, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		dst[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint16_t get_u16(const uint8_t *src)
{
	return (uint16_t)((uint16_t)src[0] << 8 | src[1]);
}

static uint32_t get_u32(const uint8_t *src)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = value << 8 | src[i];
	return value;
}

static uint64_t get_u64(const uint8_t *src)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | src[i];
	return value;
}

static int binding_digest(const uint8_t bytes[96], uint8_t digest[32])
{
	uint8_t input[sizeof(binding_domain) + 96];

	memcpy(input, binding_domain, sizeof(binding_domain));
	memcpy(input + sizeof(binding_domain), bytes, 96);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_rocksdb_binding_encode(
	const struct reffs_v4_rocksdb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN] = { 0 };
	int ret;

	if (!record || !out || !binding_valid(record))
		return -EINVAL;
	memcpy(bytes, binding_magic, sizeof(binding_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, record->phase);
	put_u32(bytes + 12, REFFS_V4_ROCKSDB_BINDING_LEN);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->state_id, 16);
	memcpy(bytes + 48, record->root_sb_id, 16);
	put_u64(bytes + 64, record->revision);
	put_u64(bytes + 72, record->boot_incarnation);
	ret = binding_digest(bytes, bytes + 96);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_binding_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_binding *record)
{
	struct reffs_v4_rocksdb_binding decoded = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_BINDING_LEN)
		return -EINVAL;
	if (memcmp(bytes, binding_magic, sizeof(binding_magic)) ||
	    get_u16(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_ROCKSDB_BINDING_LEN)
		return -EBADMSG;
	for (unsigned int i = 80; i < 96; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = binding_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 96, sizeof(digest)))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.state_id, bytes + 32, 16);
	memcpy(decoded.root_sb_id, bytes + 48, 16);
	decoded.revision = get_u64(bytes + 64);
	decoded.boot_incarnation = get_u64(bytes + 72);
	decoded.phase = get_u16(bytes + 10);
	if (!binding_valid(&decoded))
		return -EBADMSG;
	*record = decoded;
	return 0;
}
