// SPDX-License-Identifier: MIT
/*
 * sha384_software - HMAC-SHA3-256 software implementation
 *
 * Copyright (C) 2017 Maxim Integrated Products, Inc., All Rights Reserved.
 *
 */
#include "ucl_sha3.h"
#include "ucl_retdefs.h"
#include <linux/string.h>
#include "sha384_software.h"

/*
 * sha3_256_hmac_phase - one HMAC phase: SHA3-256(pad || data).
 *
 * IMPORTANT: ucl_sha3_finish() writes the *full* Keccak sponge state to the
 * digest pointer, which is SHA3_SPONGE_WORDS * 8 = 25 * 8 = 200 bytes,
 * regardless of the logical hash output length (32 bytes for SHA3-256).
 * Callers MUST supply an output buffer of at least SHA3_SPONGE_WORDS * 8
 * bytes; the meaningful digest occupies only the first UCL_SHA3_256_HASHSIZE
 * (32) bytes of that buffer.
 */
static int sha3_256_hmac_phase(const u8 *pad, const u8 *data,
			       u32 data_len, u8 *out)
{
	struct ucl_sha3_ctx ctx;
	int ret;

	ret = ucl_sha3_256_init(&ctx);
	if (ret != UCL_OK)
		goto out;
	ret = ucl_sha3_core(&ctx, pad, 136);
	if (ret != UCL_OK)
		goto out;
	ret = ucl_sha3_core(&ctx, data, data_len);
	if (ret != UCL_OK)
		goto out;
	ret = ucl_sha3_finish(out, &ctx);

out:
	memzero_explicit(&ctx, sizeof(ctx));
	return ret;
}

int sha3_256_hmac(const u8 *key, u32 key_len,
		  const u8 *message, u32 msg_len, u8 *mac)
{
	u8 thash[SHA3_SPONGE_WORDS * 8]; /* phase-1 sponge output */
	u8 tmac[SHA3_SPONGE_WORDS * 8];  /* phase-2 sponge output */
	u8 opad[136];
	u8 ipad[136];
	u32 i;

	if (key_len > 136)
		return 0;

	if (msg_len > 512)
		return 0;

	memset(opad, 0x5C, sizeof(opad));
	memset(ipad, 0x36, sizeof(ipad));

	for (i = 0; i < key_len; i++) {
		ipad[i] ^= key[i];
		opad[i] ^= key[i];
	}

	/* thash[0..199] = SHA3-256(ipad || message); digest in [0..31] */
	sha3_256_hmac_phase(ipad, message, msg_len, thash);

	/* tmac[0..199] = SHA3-256(opad || thash[0..31]); digest in [0..31] */
	sha3_256_hmac_phase(opad, thash, UCL_SHA3_256_HASHSIZE, tmac);

	/* copy only the meaningful 32-byte digest to the caller's buffer */
	memcpy(mac, tmac, UCL_SHA3_256_HASHSIZE);

	memzero_explicit(ipad, sizeof(ipad));
	memzero_explicit(opad, sizeof(opad));
	memzero_explicit(thash, sizeof(thash));
	memzero_explicit(tmac, sizeof(tmac));

	return 1;
}
