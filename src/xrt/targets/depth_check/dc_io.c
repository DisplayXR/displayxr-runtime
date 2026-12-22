// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  displayxr-depth-check: input files (depth maps, pictures).
 */

#include "dc.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

static void
set_err(char *err, size_t n, const char *msg, const char *path)
{
	if (err != NULL && n > 0) {
		snprintf(err, n, "%s: %s", path, msg);
	}
}

static bool
ends_with(const char *s, const char *suffix)
{
	const size_t a = strlen(s), b = strlen(suffix);
	if (b > a) {
		return false;
	}
	for (size_t i = 0; i < b; i++) {
		if (tolower((unsigned char)s[a - b + i]) != tolower((unsigned char)suffix[i])) {
			return false;
		}
	}
	return true;
}

uint8_t *
dc_read_file(const char *path, size_t *out_size)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return NULL;
	}
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	const long n = ftell(f);
	if (n < 0 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	uint8_t *buf = (uint8_t *)malloc((size_t)n + 1);
	if (buf == NULL) {
		fclose(f);
		return NULL;
	}
	const size_t got = fread(buf, 1, (size_t)n, f);
	fclose(f);
	if (got != (size_t)n) {
		free(buf);
		return NULL;
	}
	buf[n] = 0;
	*out_size = (size_t)n;
	return buf;
}

static bool
host_is_little_endian(void)
{
	const uint16_t one = 1;
	return *(const uint8_t *)&one == 1;
}

static void
swap_bytes(uint8_t *p, size_t size, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		uint8_t *e = p + i * size;
		for (size_t a = 0, b = size - 1; a < b; a++, b--) {
			const uint8_t t = e[a];
			e[a] = e[b];
			e[b] = t;
		}
	}
}

// PFM: "Pf\n<w> <h>\n<scale>\n" then rows BOTTOM to top; scale < 0 = little endian.
static bool
load_pfm(const uint8_t *d, size_t n, struct dc_image *out, const char **why)
{
	if (n < 8 || d[0] != 'P' || (d[1] != 'f' && d[1] != 'F')) {
		*why = "not a PFM file";
		return false;
	}
	const uint32_t ch = d[1] == 'F' ? 3u : 1u;
	size_t pos = 2;
	double hdr[3];
	for (int i = 0; i < 3; i++) {
		while (pos < n && isspace((unsigned char)d[pos])) {
			pos++;
		}
		char tok[48];
		size_t t = 0;
		while (pos < n && !isspace((unsigned char)d[pos]) && t + 1 < sizeof(tok)) {
			tok[t++] = (char)d[pos++];
		}
		tok[t] = 0;
		if (t == 0) {
			*why = "truncated PFM header";
			return false;
		}
		hdr[i] = atof(tok);
	}
	pos++; // the single whitespace byte after the scale
	if (!(hdr[0] >= 1 && hdr[1] >= 1) || hdr[0] > 65536 || hdr[1] > 65536) {
		*why = "bad PFM size";
		return false;
	}
	const uint32_t w = (uint32_t)hdr[0], h = (uint32_t)hdr[1];
	const size_t need = (size_t)w * h * ch * 4;
	if (pos + need > n) {
		*why = "truncated PFM data";
		return false;
	}
	float *raw = (float *)malloc(need);
	float *v = (float *)malloc((size_t)w * h * sizeof(float));
	if (raw == NULL || v == NULL) {
		free(raw);
		free(v);
		*why = "out of memory";
		return false;
	}
	memcpy(raw, d + pos, need);
	if ((hdr[2] < 0) != host_is_little_endian()) {
		swap_bytes((uint8_t *)raw, 4, (size_t)w * h * ch);
	}
	for (uint32_t y = 0; y < h; y++) {
		const float *row = raw + (size_t)(h - 1 - y) * w * ch;
		for (uint32_t x = 0; x < w; x++) {
			v[(size_t)y * w + x] = row[(size_t)x * ch];
		}
	}
	free(raw);
	out->w = w;
	out->h = h;
	out->channels = 1;
	out->v = v;
	return true;
}

// NPY v1-3: a 2-D (or 3-D with a size-1 axis) float32 / float64 array in C order.
static bool
load_npy(const uint8_t *d, size_t n, struct dc_image *out, const char **why)
{
	if (n < 12 || memcmp(d, "\x93NUMPY", 6) != 0) {
		*why = "not an NPY file";
		return false;
	}
	size_t hlen, hoff;
	if (d[6] == 1) {
		hlen = (size_t)d[8] | ((size_t)d[9] << 8);
		hoff = 10;
	} else {
		hlen = (size_t)d[8] | ((size_t)d[9] << 8) | ((size_t)d[10] << 16) | ((size_t)d[11] << 24);
		hoff = 12;
	}
	if (hoff + hlen > n || hlen > 4096) {
		*why = "bad NPY header";
		return false;
	}
	char hdr[4097];
	memcpy(hdr, d + hoff, hlen);
	hdr[hlen] = 0;
	const char *descr = strstr(hdr, "'descr'");
	const char *shape = strstr(hdr, "'shape'");
	if (descr == NULL || shape == NULL || strstr(hdr, "'fortran_order': True") != NULL) {
		*why = "unsupported NPY layout (need C order)";
		return false;
	}
	descr = strchr(descr + 7, '\'');
	if (descr == NULL) {
		*why = "bad NPY descr";
		return false;
	}
	descr++;
	const bool swap = (descr[0] == '>') == host_is_little_endian() && descr[0] != '|' && descr[0] != '=';
	size_t esize;
	if (descr[1] == 'f' && descr[2] == '4') {
		esize = 4;
	} else if (descr[1] == 'f' && descr[2] == '8') {
		esize = 8;
	} else {
		*why = "unsupported NPY dtype (need float32 or float64)";
		return false;
	}
	shape = strchr(shape, '(');
	if (shape == NULL) {
		*why = "bad NPY shape";
		return false;
	}
	size_t dims[4];
	int nd = 0;
	const char *p = shape + 1;
	while (*p != 0 && *p != ')' && nd < 4) {
		while (*p == ' ' || *p == ',') {
			p++;
		}
		if (*p == ')' || *p == 0) {
			break;
		}
		dims[nd++] = (size_t)strtoul(p, (char **)&p, 10);
	}
	// Drop size-1 axes (1 x H x W, H x W x 1).
	size_t hw[4];
	int k = 0;
	for (int i = 0; i < nd; i++) {
		if (dims[i] != 1) {
			hw[k++] = dims[i];
		}
	}
	if (k != 2 || hw[0] == 0 || hw[1] == 0 || hw[0] > 65536 || hw[1] > 65536) {
		*why = "NPY array is not 2-D";
		return false;
	}
	const size_t count = hw[0] * hw[1];
	const size_t data = hoff + hlen;
	if (data + count * esize > n) {
		*why = "truncated NPY data";
		return false;
	}
	uint8_t *raw = (uint8_t *)malloc(count * esize);
	float *v = (float *)malloc(count * sizeof(float));
	if (raw == NULL || v == NULL) {
		free(raw);
		free(v);
		*why = "out of memory";
		return false;
	}
	memcpy(raw, d + data, count * esize);
	if (swap) {
		swap_bytes(raw, esize, count);
	}
	for (size_t i = 0; i < count; i++) {
		if (esize == 4) {
			float f;
			memcpy(&f, raw + i * 4, 4);
			v[i] = f;
		} else {
			double f;
			memcpy(&f, raw + i * 8, 8);
			v[i] = (float)f;
		}
	}
	free(raw);
	out->h = (uint32_t)hw[0];
	out->w = (uint32_t)hw[1];
	out->channels = 1;
	out->v = v;
	return true;
}

bool
dc_load_depth(const char *path, struct dc_image *out, char *err, size_t err_len)
{
	memset(out, 0, sizeof(*out));
	size_t n = 0;
	uint8_t *d = dc_read_file(path, &n);
	if (d == NULL) {
		set_err(err, err_len, "cannot read the file", path);
		return false;
	}
	const char *why = "unknown format";
	bool ok = false;
	if (ends_with(path, ".pfm")) {
		ok = load_pfm(d, n, out, &why);
	} else if (ends_with(path, ".npy")) {
		ok = load_npy(d, n, out, &why);
	} else {
		int w = 0, h = 0, c = 0;
		const bool is16 = stbi_is_16_bit_from_memory(d, (int)n) != 0;
		if (is16) {
			stbi_us *px = stbi_load_16_from_memory(d, (int)n, &w, &h, &c, 1);
			if (px != NULL) {
				out->v = (float *)malloc((size_t)w * h * sizeof(float));
				for (size_t i = 0; out->v != NULL && i < (size_t)w * h; i++) {
					out->v[i] = (float)px[i] / 65535.0f;
				}
				stbi_image_free(px);
			}
		} else {
			stbi_uc *px = stbi_load_from_memory(d, (int)n, &w, &h, &c, 1);
			if (px != NULL) {
				out->v = (float *)malloc((size_t)w * h * sizeof(float));
				for (size_t i = 0; out->v != NULL && i < (size_t)w * h; i++) {
					out->v[i] = (float)px[i] / 255.0f;
				}
				stbi_image_free(px);
			}
		}
		if (out->v != NULL) {
			out->w = (uint32_t)w;
			out->h = (uint32_t)h;
			out->channels = 1;
			ok = true;
		} else {
			why = "not a PFM, NPY or image file this build can read";
		}
	}
	free(d);
	if (!ok) {
		set_err(err, err_len, why, path);
	}
	return ok;
}

bool
dc_load_color(const char *path, struct dc_image *out, char *err, size_t err_len)
{
	memset(out, 0, sizeof(*out));
	int w = 0, h = 0, c = 0;
	stbi_uc *px = stbi_load(path, &w, &h, &c, 3);
	if (px == NULL) {
		set_err(err, err_len, "cannot read the picture", path);
		return false;
	}
	out->v = (float *)malloc((size_t)w * h * 3 * sizeof(float));
	if (out->v == NULL) {
		stbi_image_free(px);
		set_err(err, err_len, "out of memory", path);
		return false;
	}
	for (size_t i = 0; i < (size_t)w * h * 3; i++) {
		out->v[i] = (float)px[i] / 255.0f;
	}
	stbi_image_free(px);
	out->w = (uint32_t)w;
	out->h = (uint32_t)h;
	out->channels = 3;
	return true;
}
