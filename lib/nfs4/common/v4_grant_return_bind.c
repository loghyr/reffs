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

#include "nfsv42_xdr.h"
#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_grant_return_bind.h"

#define MAX_ISSUED_MEMBERS REFFS_V4_TRUSTED_GRANT_MAX_ENTRIES
#define MAX_ISSUED_FH REFFS_V4_TRUSTED_GRANT_MAX_FH
#define MAX_ISSUED_NAME 128U

struct cursor {
	const uint8_t *next;
	size_t left;
};

struct member {
	uint8_t deviceid[16];
	uint8_t stateid[16];
	uint32_t client_tag;
	uint32_t filehandle_len;
	uint8_t filehandle[MAX_ISSUED_FH];
};

static bool nonzero(const uint8_t *bytes, size_t length);

static const uint8_t trusted_cursor_magic[8] = {
	'F', 'F', 'V', '2', 'T', 'O', 'K', '1',
};

int reffs_v4_trusted_cursor_encode(
	const struct reffs_v4_trusted_cursor_record *record, uint8_t *bytes,
	size_t capacity, size_t *written)
{
	uint8_t staged[REFFS_V4_TRUSTED_CURSOR_RECORD_LEN] = { 0 };

	if (!record || !bytes || !written ||
	    !nonzero(record->cursor.issuer_id,
		     sizeof(record->cursor.issuer_id)) ||
	    !nonzero(record->store_id, sizeof(record->store_id)) ||
	    !nonzero(record->super_id, sizeof(record->super_id)) ||
	    !nonzero(record->cursor.next_other,
		     sizeof(record->cursor.next_other)))
		return -EINVAL;
	if (capacity < sizeof(staged))
		return -ENOSPC;
	memcpy(staged, trusted_cursor_magic, sizeof(trusted_cursor_magic));
	staged[11] = 1; /* format version */
	staged[15] = REFFS_V4_TRUSTED_CURSOR_RECORD_LEN;
	memcpy(staged + 16, record->cursor.issuer_id, 16);
	memcpy(staged + 32, record->store_id, 16);
	memcpy(staged + 48, record->super_id, 16);
	memcpy(staged + 64, record->cursor.next_other,
	       REFFS_V4_TRUSTED_OTHER_LEN);
	if (!SHA256(staged, REFFS_V4_TRUSTED_CURSOR_BODY_LEN,
		    staged + REFFS_V4_TRUSTED_CURSOR_BODY_LEN))
		return -EIO;
	memcpy(bytes, staged, sizeof(staged));
	*written = sizeof(staged);
	return 0;
}

int reffs_v4_trusted_cursor_decode(const uint8_t *bytes, size_t length,
				   struct reffs_v4_trusted_cursor_record *record)
{
	struct reffs_v4_trusted_cursor_record staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	static const uint8_t version[4] = { 0, 0, 0, 1 };
	static const uint8_t encoded_length[4] = {
		0,
		0,
		0,
		REFFS_V4_TRUSTED_CURSOR_RECORD_LEN,
	};

	if (!bytes || !record || length != REFFS_V4_TRUSTED_CURSOR_RECORD_LEN)
		return -EINVAL;
	if (memcmp(bytes, trusted_cursor_magic, sizeof(trusted_cursor_magic)) ||
	    memcmp(bytes + 8, version, sizeof(version)) ||
	    memcmp(bytes + 12, encoded_length, sizeof(encoded_length)) ||
	    !nonzero(bytes + 16, 16) || !nonzero(bytes + 32, 16) ||
	    !nonzero(bytes + 48, 16) || !nonzero(bytes + 64, 12) ||
	    !SHA256(bytes, REFFS_V4_TRUSTED_CURSOR_BODY_LEN, digest) ||
	    CRYPTO_memcmp(digest, bytes + REFFS_V4_TRUSTED_CURSOR_BODY_LEN,
			  sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.cursor.issuer_id, bytes + 16, 16);
	memcpy(staged.store_id, bytes + 32, 16);
	memcpy(staged.super_id, bytes + 48, 16);
	memcpy(staged.cursor.next_other, bytes + 64, 12);
	*record = staged;
	return 0;
}

int reffs_v4_trusted_cursor_recovery_check(
	const struct reffs_v4_trusted_cursor_record *record,
	const struct reffs_v4_trusted_cursor_scope *scope)
{
	if (!record || !scope ||
	    !nonzero(record->cursor.issuer_id,
		     sizeof(record->cursor.issuer_id)) ||
	    !nonzero(record->store_id, sizeof(record->store_id)) ||
	    !nonzero(record->super_id, sizeof(record->super_id)) ||
	    !nonzero(record->cursor.next_other,
		     sizeof(record->cursor.next_other)) ||
	    !nonzero(scope->issuer_id, sizeof(scope->issuer_id)) ||
	    !nonzero(scope->store_id, sizeof(scope->store_id)) ||
	    !nonzero(scope->super_id, sizeof(scope->super_id)))
		return -EINVAL;
	if (memcmp(record->cursor.issuer_id, scope->issuer_id,
		   sizeof(scope->issuer_id)) ||
	    memcmp(record->store_id, scope->store_id,
		   sizeof(scope->store_id)) ||
	    memcmp(record->super_id, scope->super_id, sizeof(scope->super_id)))
		return -EXDEV;
	if (memcmp(record->cursor.next_other, scope->minimum_next_other,
		   sizeof(scope->minimum_next_other)) < 0)
		return -ESTALE;
	return 0;
}

static bool increment_other(uint8_t other[REFFS_V4_TRUSTED_OTHER_LEN])
{
	for (size_t i = REFFS_V4_TRUSTED_OTHER_LEN; i > 0; i--)
		if (++other[i - 1])
			return true;
	return false;
}

static bool special_trusted_other(const uint8_t other[12])
{
	uint8_t any = 0, not_ones = 0;

	for (size_t i = 0; i < 12; i++) {
		any |= other[i];
		not_ones |= other[i] ^ 0xff;
	}
	return !any || !not_ones;
}

int reffs_v4_trusted_token_next_plan(
	const struct reffs_v4_trusted_token_cursor *current,
	const uint8_t common_stateid[16],
	struct reffs_v4_trusted_token_cursor *next_cursor,
	uint8_t stateid_out[16])
{
	struct reffs_v4_trusted_token_cursor staged;
	uint8_t stateid[16] = { 0 };

	if (!current || !common_stateid || !next_cursor || !stateid_out ||
	    !nonzero(current->issuer_id, sizeof(current->issuer_id)) ||
	    special_trusted_other(common_stateid + 4) ||
	    !nonzero(current->next_other, REFFS_V4_TRUSTED_OTHER_LEN))
		return -EINVAL;
	if (special_trusted_other(current->next_other))
		return -ENOSPC;
	staged = *current;
	if (!memcmp(staged.next_other, common_stateid + 4,
		    REFFS_V4_TRUSTED_OTHER_LEN)) {
		if (!increment_other(staged.next_other) ||
		    special_trusted_other(staged.next_other))
			return -ENOSPC;
	}
	memcpy(stateid + 4, staged.next_other, REFFS_V4_TRUSTED_OTHER_LEN);
	if (!increment_other(staged.next_other))
		return -ENOSPC;
	*next_cursor = staged;
	memcpy(stateid_out, stateid, sizeof(stateid));
	return 0;
}

static const uint8_t *take(struct cursor *cursor, size_t length)
{
	const uint8_t *bytes;

	if (length > cursor->left)
		return NULL;
	bytes = cursor->next;
	cursor->next += length;
	cursor->left -= length;
	return bytes;
}

static bool read_u32(struct cursor *cursor, uint32_t *value)
{
	const uint8_t *bytes = take(cursor, 4);

	if (!bytes)
		return false;
	*value = ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
		 ((uint32_t)bytes[2] << 8) | bytes[3];
	return true;
}

static bool read_u64(struct cursor *cursor, uint64_t *value)
{
	uint32_t high, low;

	if (!read_u32(cursor, &high) || !read_u32(cursor, &low))
		return false;
	*value = ((uint64_t)high << 32) | low;
	return true;
}

static bool take_opaque(struct cursor *cursor, uint32_t minimum,
			uint32_t maximum, const uint8_t **value,
			uint32_t *value_len)
{
	uint32_t length;
	size_t padded;
	const uint8_t *bytes;

	if (!read_u32(cursor, &length) || length < minimum || length > maximum)
		return false;
	padded = (size_t)length + ((4 - length % 4) % 4);
	bytes = take(cursor, padded);
	if (!bytes)
		return false;
	for (size_t i = length; i < padded; i++)
		if (bytes[i])
			return false;
	if (value)
		*value = bytes;
	if (value_len)
		*value_len = length;
	return true;
}

static bool skip_opaque(struct cursor *cursor, uint32_t minimum,
			uint32_t maximum)
{
	return take_opaque(cursor, minimum, maximum, NULL, NULL);
}

static bool range_contains(uint64_t outer_offset, uint64_t outer_length,
			   uint64_t inner_offset, uint64_t inner_length)
{
	if (!outer_length || !inner_length ||
	    (outer_length == UINT64_MAX && outer_offset) ||
	    (inner_length == UINT64_MAX && inner_offset))
		return false;
	if (outer_length == UINT64_MAX)
		return inner_length == UINT64_MAX ||
		       inner_offset <= UINT64_MAX - inner_length;
	if (inner_length == UINT64_MAX ||
	    outer_offset > UINT64_MAX - outer_length ||
	    inner_offset > UINT64_MAX - inner_length)
		return false;
	return inner_offset >= outer_offset &&
	       inner_offset + inner_length <= outer_offset + outer_length;
}

/* The current issuer emits at most 32 files: one stripe per mirror and
 * one file-info version per DS. Refuse a different shape until it is
 * assigned an explicit membership rule. No rpcgen allocation is needed. */
static int issued_members(const struct reffs_v4_issued_layout *grant,
			  struct member members[MAX_ISSUED_MEMBERS],
			  size_t *member_count)
{
	struct cursor cursor = { grant->body, grant->body_len };
	uint32_t mirrors, stripes, servers, infos, value;
	uint32_t coding, data, parity, striping, unit, client_id, checksum;
	const uint8_t *deviceid, *stateid, *filehandle;
	uint32_t filehandle_len;
	size_t count = 0;

	if (grant->encoding != FFV2_ENCODING_PASSTHROUGH &&
	    grant->encoding != FFV2_ENCODING_REPLICATED)
		return -EOPNOTSUPP; /* parity range policy is not assigned */
	if (!grant->body || !grant->body_len ||
	    grant->body_len > REFFS_V4_ISSUED_LAYOUT_MAX_BODY ||
	    !read_u32(&cursor, &mirrors) || !mirrors ||
	    mirrors > MAX_ISSUED_MEMBERS)
		return -EBADMSG;
	for (uint32_t m = 0; m < mirrors; m++) {
		if (!read_u32(&cursor, &coding) || !read_u32(&cursor, &data) ||
		    !read_u32(&cursor, &parity) ||
		    !read_u32(&cursor, &striping) ||
		    !read_u32(&cursor, &unit) ||
		    !read_u32(&cursor, &client_id) ||
		    !read_u32(&cursor, &checksum) ||
		    !read_u32(&cursor, &stripes) || stripes != 1 ||
		    !read_u32(&cursor, &servers) || !servers ||
		    servers > MAX_ISSUED_MEMBERS - count ||
		    coding != grant->encoding ||
		    striping != FFV2_STRIPING_DENSE || unit < 64 ||
		    !client_id ||
		    (coding == FFV2_ENCODING_REPLICATED &&
		     client_id == UINT32_MAX) ||
		    !checksum || chunk_checksum_expected_len(checksum) < 0 ||
		    servers != 1 ||
		    (coding == FFV2_ENCODING_PASSTHROUGH &&
		     (data != 1 || parity != mirrors - 1)) ||
		    (coding == FFV2_ENCODING_REPLICATED &&
		     (data != mirrors || parity)))
			return -EBADMSG;
		for (uint32_t s = 0; s < servers; s++) {
			deviceid = take(&cursor, 16);
			if (!deviceid || !read_u32(&cursor, &value) ||
			    !read_u32(&cursor, &infos) || infos != 1)
				return -EBADMSG;
			stateid = take(&cursor, 16);
			if (!stateid ||
			    !take_opaque(&cursor, 1, MAX_ISSUED_FH, &filehandle,
					 &filehandle_len) ||
			    !skip_opaque(&cursor, 0, MAX_ISSUED_NAME) ||
			    !skip_opaque(&cursor, 0, MAX_ISSUED_NAME) ||
			    !read_u32(&cursor, &value))
				return -EBADMSG;
			if (coding == FFV2_ENCODING_REPLICATED &&
			    (stateid[0] || stateid[1] || stateid[2] ||
			     stateid[3] || special_trusted_other(stateid + 4) ||
			     !memcmp(stateid + 4, grant->stateid + 4, 12)))
				return -EBADMSG;
			for (size_t i = 0; i < count; i++) {
				if (coding == FFV2_ENCODING_REPLICATED &&
				    !memcmp(members[i].stateid + 4, stateid + 4,
					    12))
					return -EBADMSG;
				if (!memcmp(members[i].deviceid, deviceid,
					    16) &&
				    !memcmp(members[i].stateid, stateid, 16))
					return -EBADMSG;
			}
			memcpy(members[count].deviceid, deviceid, 16);
			memcpy(members[count].stateid, stateid, 16);
			members[count].client_tag = client_id;
			members[count].filehandle_len = filehandle_len;
			memcpy(members[count].filehandle, filehandle,
			       filehandle_len);
			count++;
		}
	}
	if (!read_u32(&cursor, &value) || !read_u32(&cursor, &value) ||
	    cursor.left)
		return -EBADMSG;
	*member_count = count;
	return 0;
}

int reffs_v4_issued_layout_body_supported(
	const struct reffs_v4_issued_layout *grant)
{
	struct member members[MAX_ISSUED_MEMBERS];
	size_t member_count;

	if (!grant)
		return -EINVAL;
	return issued_members(grant, members, &member_count);
}

int reffs_v4_trusted_grant_plan(const struct reffs_v4_issued_layout *grant,
				struct reffs_v4_trusted_grant_entry *entries,
				size_t capacity, size_t *entry_count)
{
	struct member members[MAX_ISSUED_MEMBERS] = { 0 };
	size_t count;
	int ret;

	if (!grant || !entries || !entry_count)
		return -EINVAL;
	if (grant->encoding != FFV2_ENCODING_REPLICATED)
		return -EOPNOTSUPP;
	if (!nonzero(grant->store_id, 16) || !nonzero(grant->super_id, 16) ||
	    !nonzero(grant->file_id, 16) || !grant->inode_no ||
	    !grant->grant_serial || !grant->clientid ||
	    special_trusted_other(grant->stateid + 4) ||
	    (grant->iomode != LAYOUTIOMODE4_READ &&
	     grant->iomode != LAYOUTIOMODE4_RW) ||
	    !grant->length || (grant->length == UINT64_MAX && grant->offset) ||
	    (grant->length != UINT64_MAX &&
	     grant->offset > UINT64_MAX - grant->length))
		return -EBADMSG;
	ret = issued_members(grant, members, &count);
	if (ret)
		return ret;
	if (count > capacity)
		return -ENOSPC;
	for (size_t i = 0; i < count; i++) {
		struct reffs_v4_trusted_grant_entry staged = { 0 };

		memcpy(staged.deviceid, members[i].deviceid, 16);
		memcpy(staged.stateid, members[i].stateid, 16);
		staged.client_tag = members[i].client_tag;
		staged.filehandle_len = members[i].filehandle_len;
		memcpy(staged.filehandle, members[i].filehandle,
		       members[i].filehandle_len);
		entries[i] = staged;
	}
	*entry_count = count;
	return 0;
}

static bool member_matches(const struct member *members, size_t count,
			   const uint8_t deviceid[16],
			   const uint8_t stateid[16])
{
	for (size_t i = 0; i < count; i++)
		if (!memcmp(members[i].deviceid, deviceid, 16) &&
		    !memcmp(members[i].stateid, stateid, 16))
			return true;
	return false;
}

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static bool identities_match(const struct reffs_v4_issued_layout *grant,
			     const struct reffs_v4_ioerr_batch *batch)
{
	return nonzero(grant->store_id, 16) && nonzero(grant->super_id, 16) &&
	       nonzero(grant->file_id, 16) && nonzero(grant->stateid, 16) &&
	       grant->inode_no && grant->grant_serial && grant->clientid &&
	       batch->reclaim <= 1 &&
	       (grant->iomode == LAYOUTIOMODE4_READ ||
		grant->iomode == LAYOUTIOMODE4_RW) &&
	       !memcmp(grant->store_id, batch->store_id, 16) &&
	       !memcmp(grant->super_id, batch->super_id, 16) &&
	       !memcmp(grant->file_id, batch->file_id, 16) &&
	       grant->inode_no == batch->inode_no &&
	       grant->grant_serial == batch->grant_serial &&
	       grant->clientid == batch->clientid &&
	       !memcmp(grant->client_verifier, batch->client_verifier, 8) &&
	       !memcmp(grant->stateid, batch->stateid, 16) &&
	       batch->layout_type == LAYOUT4_FLEX_FILES_V2 &&
	       (batch->iomode == grant->iomode ||
		batch->iomode == LAYOUTIOMODE4_ANY) &&
	       range_contains(grant->offset, grant->length, batch->offset,
			      batch->length);
}

int reffs_v4_grant_receipts_bind(const struct reffs_v4_issued_layout *grant,
				 const struct reffs_v4_ioerr_batch *batch,
				 const struct reffs_v4_ioerr_receipt *receipts,
				 size_t receipt_count,
				 size_t receipt_seal_bytes)
{
	struct member members[MAX_ISSUED_MEMBERS];
	uint8_t encoded[REFFS_V4_IOERR_RECEIPT_LEN];
	size_t member_count;
	int ret;

	if (!grant || !batch || !receipts || !receipt_count ||
	    receipt_count != batch->receipt_count ||
	    receipt_count > MAX_ISSUED_MEMBERS ||
	    receipt_seal_bytes != receipt_count * 32 || !batch->receipt_seals)
		return -EINVAL;
	if (!identities_match(grant, batch))
		return -EBADMSG;
	ret = issued_members(grant, members, &member_count);
	if (ret)
		return ret;
	for (size_t i = 0; i < receipt_count; i++) {
		const struct reffs_v4_ioerr_receipt *receipt = &receipts[i];

		if (memcmp(receipt->store_id, grant->store_id, 16) ||
		    memcmp(receipt->super_id, grant->super_id, 16) ||
		    memcmp(receipt->file_id, grant->file_id, 16) ||
		    receipt->inode_no != grant->inode_no ||
		    !range_contains(batch->offset, batch->length,
				    receipt->offset, receipt->length) ||
		    !member_matches(members, member_count, receipt->deviceid,
				    receipt->stateid))
			return -EBADMSG;
		ret = reffs_v4_ioerr_receipt_encode(receipt, encoded,
						    sizeof(encoded));
		if (ret || CRYPTO_memcmp(encoded + 128,
					 batch->receipt_seals + i * 32, 32))
			return -EBADMSG;
	}
	return 0;
}

int reffs_v4_grant_return_bind(const struct reffs_v4_issued_layout *grant,
			       const struct reffs_v4_ioerr_batch *batch,
			       const uint8_t *raw_body, size_t raw_body_len,
			       const struct reffs_v4_ioerr_receipt *receipts,
			       size_t receipt_count, size_t receipt_seal_bytes)
{
	struct cursor cursor = { raw_body, raw_body_len };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint32_t errors, devices, stats, status, opnum;
	uint64_t offset, length;
	const uint8_t *stateid, *deviceid;
	size_t next = 0;
	int ret;

	if (!raw_body || !raw_body_len)
		return -EINVAL;
	ret = reffs_v4_grant_receipts_bind(grant, batch, receipts,
					   receipt_count, receipt_seal_bytes);
	if (ret)
		return ret;
	if (!SHA256(raw_body, raw_body_len, digest))
		return -EIO;
	if (CRYPTO_memcmp(digest, batch->raw_body_digest, sizeof(digest)))
		return -EBADMSG;
	if (!read_u32(&cursor, &errors) || !errors || errors > receipt_count)
		return -EBADMSG;
	for (uint32_t e = 0; e < errors; e++) {
		if (!read_u64(&cursor, &offset) ||
		    !read_u64(&cursor, &length) ||
		    !range_contains(batch->offset, batch->length, offset,
				    length))
			return -EBADMSG;
		stateid = take(&cursor, 16);
		if (!stateid || !read_u32(&cursor, &devices) || !devices ||
		    devices > receipt_count - next)
			return -EBADMSG;
		for (uint32_t d = 0; d < devices; d++) {
			const struct reffs_v4_ioerr_receipt *receipt =
				&receipts[next];

			deviceid = take(&cursor, 16);
			if (!deviceid || !read_u32(&cursor, &status) ||
			    !read_u32(&cursor, &opnum) ||
			    memcmp(receipt->store_id, grant->store_id, 16) ||
			    memcmp(receipt->super_id, grant->super_id, 16) ||
			    memcmp(receipt->file_id, grant->file_id, 16) ||
			    receipt->inode_no != grant->inode_no ||
			    memcmp(receipt->stateid, stateid, 16) ||
			    memcmp(receipt->deviceid, deviceid, 16) ||
			    receipt->offset != offset ||
			    receipt->length != length ||
			    receipt->status != status ||
			    receipt->opnum != opnum)
				return -EBADMSG;
			next++;
		}
	}
	if (next != receipt_count || !read_u32(&cursor, &stats))
		return -EBADMSG;
	if (stats)
		return -EOPNOTSUPP; /* no stats-retention contract yet */
	return cursor.left ? -EBADMSG : 0;
}

int reffs_v4_grant_return_collect(const uint8_t *raw_body, size_t raw_body_len,
				  struct reffs_v4_ioerr_batch *batch,
				  struct reffs_v4_ioerr_receipt *receipts_out,
				  size_t receipt_capacity, uint8_t *seals_out,
				  size_t seal_capacity)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_ISSUED_MEMBERS] = { 0 };
	uint8_t seals[MAX_ISSUED_MEMBERS * SHA256_DIGEST_LENGTH];
	uint8_t encoded[REFFS_V4_IOERR_RECEIPT_LEN];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	struct cursor cursor = { raw_body, raw_body_len };
	uint32_t errors, devices, stats, status, opnum;
	uint64_t offset, length;
	const uint8_t *stateid, *deviceid;
	size_t count = 0;

	if (!raw_body || !raw_body_len || !batch || !receipts_out || !seals_out)
		return -EINVAL;
	if (!read_u32(&cursor, &errors) || !errors ||
	    errors > MAX_ISSUED_MEMBERS)
		return -EBADMSG;
	for (uint32_t e = 0; e < errors; e++) {
		if (!read_u64(&cursor, &offset) ||
		    !read_u64(&cursor, &length) ||
		    !range_contains(batch->offset, batch->length, offset,
				    length))
			return -EBADMSG;
		stateid = take(&cursor, 16);
		if (!stateid || !read_u32(&cursor, &devices) || !devices ||
		    devices > MAX_ISSUED_MEMBERS - count)
			return -EBADMSG;
		for (uint32_t d = 0; d < devices; d++) {
			struct reffs_v4_ioerr_receipt *receipt =
				&receipts[count];

			deviceid = take(&cursor, 16);
			if (!deviceid || !read_u32(&cursor, &status) ||
			    !read_u32(&cursor, &opnum))
				return -EBADMSG;
			memcpy(receipt->store_id, batch->store_id, 16);
			memcpy(receipt->super_id, batch->super_id, 16);
			memcpy(receipt->file_id, batch->file_id, 16);
			receipt->inode_no = batch->inode_no;
			memcpy(receipt->stateid, stateid, 16);
			memcpy(receipt->deviceid, deviceid, 16);
			receipt->offset = offset;
			receipt->length = length;
			receipt->status = status;
			receipt->opnum = opnum;
			if (reffs_v4_ioerr_receipt_encode(receipt, encoded,
							  sizeof(encoded)))
				return -EBADMSG;
			memcpy(seals + count * SHA256_DIGEST_LENGTH,
			       encoded + REFFS_V4_IOERR_RECEIPT_LEN -
				       SHA256_DIGEST_LENGTH,
			       SHA256_DIGEST_LENGTH);
			count++;
		}
	}
	if (!read_u32(&cursor, &stats))
		return -EBADMSG;
	if (stats)
		return -EOPNOTSUPP;
	if (cursor.left)
		return -EBADMSG;
	if (count > receipt_capacity ||
	    count * SHA256_DIGEST_LENGTH > seal_capacity)
		return -ENOSPC;
	if (!SHA256(raw_body, raw_body_len, digest))
		return -EIO;
	memcpy(receipts_out, receipts, count * sizeof(*receipts));
	memcpy(seals_out, seals, count * SHA256_DIGEST_LENGTH);
	memcpy(batch->raw_body_digest, digest, sizeof(digest));
	batch->receipt_count = count;
	batch->receipt_seals = seals_out;
	return 0;
}

int reffs_v4_grant_return_select(const struct reffs_v4_issued_layout *grants,
				 size_t grant_count,
				 const struct reffs_v4_ioerr_batch *batch,
				 const uint8_t *raw_body, size_t raw_body_len,
				 const struct reffs_v4_ioerr_receipt *receipts,
				 size_t receipt_count,
				 size_t receipt_seal_bytes,
				 uint64_t *selected_serial)
{
	struct reffs_v4_ioerr_batch candidate;
	const struct reffs_v4_issued_layout *selected = NULL;
	int ret;

	if (!grants || !grant_count || !batch || batch->grant_serial ||
	    !selected_serial)
		return -EINVAL;
	candidate = *batch;
	for (size_t i = 0; i < grant_count; i++) {
		candidate.grant_serial = grants[i].grant_serial;
		if (!identities_match(&grants[i], &candidate))
			continue;
		if (selected)
			return -EEXIST;
		selected = &grants[i];
	}
	if (!selected)
		return -ENOENT;
	candidate.grant_serial = selected->grant_serial;
	ret = reffs_v4_grant_return_bind(selected, &candidate, raw_body,
					 raw_body_len, receipts, receipt_count,
					 receipt_seal_bytes);
	if (ret)
		return ret;
	*selected_serial = selected->grant_serial;
	return 0;
}

int reffs_v4_grant_return_prepare(const struct reffs_v4_issued_layout *grants,
				  size_t grant_count, const uint8_t *raw_body,
				  size_t raw_body_len,
				  struct reffs_v4_ioerr_batch *batch,
				  struct reffs_v4_ioerr_receipt *receipts_out,
				  size_t receipt_capacity, uint8_t *seals_out,
				  size_t seal_capacity)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_ISSUED_MEMBERS] = { 0 };
	uint8_t seals[MAX_ISSUED_MEMBERS * SHA256_DIGEST_LENGTH];
	struct reffs_v4_ioerr_batch candidate;
	uint64_t serial;
	int ret;

	if (!grants || !grant_count || !raw_body || !batch ||
	    batch->grant_serial || !receipts_out || !seals_out)
		return -EINVAL;
	candidate = *batch;
	ret = reffs_v4_grant_return_collect(raw_body, raw_body_len, &candidate,
					    receipts, MAX_ISSUED_MEMBERS, seals,
					    sizeof(seals));
	if (ret)
		return ret;
	ret = reffs_v4_grant_return_select(
		grants, grant_count, &candidate, raw_body, raw_body_len,
		receipts, candidate.receipt_count,
		candidate.receipt_count * SHA256_DIGEST_LENGTH, &serial);
	if (ret)
		return ret;
	if (candidate.receipt_count > receipt_capacity ||
	    candidate.receipt_count * SHA256_DIGEST_LENGTH > seal_capacity)
		return -ENOSPC;
	memcpy(receipts_out, receipts,
	       candidate.receipt_count * sizeof(*receipts));
	memcpy(seals_out, seals,
	       candidate.receipt_count * SHA256_DIGEST_LENGTH);
	candidate.grant_serial = serial;
	candidate.receipt_seals = seals_out;
	*batch = candidate;
	return 0;
}
