// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get verification, POSIX half: SHA-256 of a file (the compact
 *         FIPS 180-4 implementation in aux/util, compiled in as a source file:
 *         dxr-get links nothing from the runtime). The asset's signature is
 *         get_sig.c's.
 */

#include "get.h"

#include "util/u_sha256.h"

#include <stdio.h>

bool
dxr_sha256_file(const char *path, char out_hex[65])
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return false;
	}
	struct u_sha256 s;
	u_sha256_init(&s);
	static unsigned char buf[1 << 20];
	bool ok = true;
	for (;;) {
		const size_t got = fread(buf, 1, sizeof(buf), f);
		if (got > 0) {
			u_sha256_update(&s, buf, got);
		}
		if (got < sizeof(buf)) {
			ok = ferror(f) == 0;
			break;
		}
	}
	fclose(f);
	if (!ok) {
		return false;
	}
	uint8_t d[32];
	u_sha256_final(&s, d);
	for (int i = 0; i < 32; i++) {
		(void)snprintf(out_hex + 2 * i, 3, "%02x", d[i]);
	}
	return true;
}
