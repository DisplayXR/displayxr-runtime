// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: the detached Ed25519 signature of an asset (see get_sig.h).
 */

// Also built into tests/tests_get_catalog, which does not set this on the command line.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "get_sig.h"

#include "monocypher.h"
#include "util/u_sha256.h"

#include <stdio.h>
#include <string.h>

static int
b64v(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '+') {
		return 62;
	}
	if (c == '/') {
		return 63;
	}
	return -1;
}

int
dxr_b64_decode(const char *in, uint8_t *out, int cap)
{
	uint32_t acc = 0;
	int bits = 0, n = 0;
	for (; *in && *in != '='; in++) {
		if (*in == '\n' || *in == '\r' || *in == ' ' || *in == '\t') {
			continue;
		}
		int v = b64v(*in);
		if (v < 0) {
			return -1;
		}
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (n >= cap) {
				return -1;
			}
			out[n++] = (uint8_t)(acc >> bits);
		}
	}
	return n;
}

void
dxr_ed25519_key_id(const uint8_t pub[32], char out[9])
{
	uint8_t d[32];
	u_sha256(pub, 32, d);
	for (int i = 0; i < 4; i++) {
		(void)snprintf(out + 2 * i, 3, "%02x", d[i]);
	}
}

/*
 * Ed25519 verification is SHA-512(R || A || M) reduced, then one curve
 * equation: crypto_ed25519_check() does exactly this over a message in
 * memory. Here M is fed in pieces, so a package is never held whole.
 */
void
dxr_ed25519_stream_init(struct dxr_ed25519_stream *s, const uint8_t sig[64], const uint8_t pub[32])
{
	memcpy(s->sig, sig, 64);
	memcpy(s->pub, pub, 32);
	crypto_sha512_init(&s->sha);
	crypto_sha512_update(&s->sha, s->sig, 32);
	crypto_sha512_update(&s->sha, s->pub, 32);
}

void
dxr_ed25519_stream_update(struct dxr_ed25519_stream *s, const void *data, size_t n)
{
	crypto_sha512_update(&s->sha, (const uint8_t *)data, n);
}

bool
dxr_ed25519_stream_ok(struct dxr_ed25519_stream *s)
{
	uint8_t hash[64], h_ram[32];
	crypto_sha512_final(&s->sha, hash);
	crypto_eddsa_reduce(h_ram, hash);
	return crypto_eddsa_check_equation(s->sig, s->pub, h_ram) == 0;
}

int
dxr_asset_verify_detached(const struct dxr_catalog *c,
                          const cJSON *item,
                          const cJSON *asset,
                          const char *path,
                          const char *sig_text,
                          char *reason,
                          size_t reason_size)
{
	uint8_t pub[32], sig[64];
	char kid[9];
	int r = dxr_asset_ed25519_key(c, item, asset, pub, kid, reason, reason_size);
	if (r != DXR_GET_OK) {
		return DXR_GET_VERIFY;
	}
	if (sig_text == NULL) {
		(void)snprintf(reason, reason_size, "no detached signature was published beside it (<asset URL>.sig)");
		return DXR_GET_VERIFY;
	}
	// The whole body must be one signature: 64 bytes, then only its padding
	// and white space (dxr_b64_decode stops at the first '=').
	uint8_t extra[65];
	const int n = dxr_b64_decode(sig_text, extra, (int)sizeof(extra));
	const char *pad = strchr(sig_text, '=');
	bool tail_ok = true;
	for (const char *p = pad; p != NULL && *p != '\0'; p++) {
		tail_ok = tail_ok && (*p == '=' || *p == '\n' || *p == '\r' || *p == ' ' || *p == '\t');
	}
	if (n != 64 || !tail_ok) {
		(void)snprintf(reason, reason_size, "its .sig is not base64 of a 64-byte Ed25519 signature");
		return DXR_GET_VERIFY;
	}
	memcpy(sig, extra, 64);
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		(void)snprintf(reason, reason_size, "the downloaded file cannot be read back");
		return DXR_GET_VERIFY;
	}
	struct dxr_ed25519_stream s;
	dxr_ed25519_stream_init(&s, sig, pub);
	static uint8_t buf[1 << 20];
	bool io_ok = true;
	for (;;) {
		const size_t got = fread(buf, 1, sizeof(buf), f);
		if (got > 0) {
			dxr_ed25519_stream_update(&s, buf, got);
		}
		if (got < sizeof(buf)) {
			io_ok = ferror(f) == 0;
			break;
		}
	}
	fclose(f);
	if (!io_ok) {
		(void)snprintf(reason, reason_size, "the downloaded file cannot be read back");
		return DXR_GET_VERIFY;
	}
	if (!dxr_ed25519_stream_ok(&s)) {
		(void)snprintf(reason, reason_size, "its Ed25519 signature does not verify under key %s", kid);
		return DXR_GET_VERIFY;
	}
	(void)snprintf(reason, reason_size, "signed with key %s", kid);
	return DXR_GET_OK;
}
