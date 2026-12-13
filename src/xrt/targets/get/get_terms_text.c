// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A licence text as bytes, and how a front end shows exactly those
 *         bytes. See get_terms_text.h.
 */

#include "get_terms_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *
dxr_terms_encoding_word(enum dxr_terms_encoding e)
{
	switch (e) {
	case DXR_TERMS_ENC_UTF8: return "utf-8";
	case DXR_TERMS_ENC_UTF8_BOM: return "utf-8-bom";
	case DXR_TERMS_ENC_UTF16LE: return "utf-16le";
	case DXR_TERMS_ENC_UTF16BE: return "utf-16be";
	default: return NULL;
	}
}

enum dxr_terms_encoding
dxr_terms_encoding_parse(const char *word)
{
	if (word == NULL) {
		return DXR_TERMS_ENC_NONE;
	}
	for (int e = DXR_TERMS_ENC_UTF8; e <= DXR_TERMS_ENC_UTF16BE; e++) {
		if (strcmp(word, dxr_terms_encoding_word((enum dxr_terms_encoding)e)) == 0) {
			return (enum dxr_terms_encoding)e;
		}
	}
	return DXR_TERMS_ENC_NONE;
}

static void
say(char *why, size_t cap, const char *what, size_t at)
{
	if (why != NULL && cap > 0) {
		(void)snprintf(why, cap, "%s (at byte %zu)", what, at);
	}
}

//! A code point a screen shows as itself (see the header): not NUL, not a control but TAB/LF/CR/FF.
static bool
shown_as_itself(uint32_t cp)
{
	if (cp < 0x20) {
		return cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f';
	}
	return cp != 0x7F && !(cp >= 0x80 && cp <= 0x9F);
}

//! Append @p cp as UTF-8 at @p o (room for 4 bytes is the caller's).
static size_t
put_utf8(char *o, uint32_t cp)
{
	if (cp < 0x80) {
		o[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		o[0] = (char)(0xC0 | (cp >> 6));
		o[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		o[0] = (char)(0xE0 | (cp >> 12));
		o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		o[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	o[0] = (char)(0xF0 | (cp >> 18));
	o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	o[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

/*!
 * Read one strictly valid UTF-8 sequence at @p s (@p n bytes left). Returns
 * its length (1..4) with the code point in @p cp, or 0 when it is not valid
 * (overlong, truncated, a surrogate, above U+10FFFF, a stray continuation).
 */
static size_t
get_utf8(const uint8_t *s, size_t n, uint32_t *cp)
{
	const uint8_t b = s[0];
	size_t len;
	uint32_t c, min;
	if (b < 0x80) {
		*cp = b;
		return 1;
	} else if (b >= 0xC2 && b <= 0xDF) {
		len = 2, c = b & 0x1F, min = 0x80;
	} else if (b >= 0xE0 && b <= 0xEF) {
		len = 3, c = b & 0x0F, min = 0x800;
	} else if (b >= 0xF0 && b <= 0xF4) {
		len = 4, c = b & 0x07, min = 0x10000;
	} else {
		return 0; // 0x80..0xC1 (continuation, or overlong 2-byte lead), 0xF5..0xFF
	}
	if (n < len) {
		return 0;
	}
	for (size_t i = 1; i < len; i++) {
		if ((s[i] & 0xC0) != 0x80) {
			return 0;
		}
		c = (c << 6) | (s[i] & 0x3F);
	}
	if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
		return 0;
	}
	*cp = c;
	return len;
}

enum dxr_terms_encoding
dxr_terms_decode(const uint8_t *bytes, size_t len, char **out, size_t *out_len, char *why, size_t why_cap)
{
	if (out != NULL) {
		*out = NULL;
	}
	if (out_len != NULL) {
		*out_len = 0;
	}
	if (why != NULL && why_cap > 0) {
		why[0] = '\0';
	}
	if (bytes == NULL && len > 0) {
		say(why, why_cap, "no text", 0);
		return DXR_TERMS_ENC_NONE;
	}

	enum dxr_terms_encoding enc = DXR_TERMS_ENC_UTF8;
	size_t at = 0;
	if (len >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
		enc = DXR_TERMS_ENC_UTF8_BOM, at = 3;
	} else if (len >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
		enc = DXR_TERMS_ENC_UTF16LE, at = 2;
	} else if (len >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
		enc = DXR_TERMS_ENC_UTF16BE, at = 2;
	}
	const bool wide = enc == DXR_TERMS_ENC_UTF16LE || enc == DXR_TERMS_ENC_UTF16BE;
	if (wide && (len - at) % 2 != 0) {
		say(why, why_cap, "UTF-16 text of an odd number of bytes", len);
		return DXR_TERMS_ENC_NONE;
	}

	// UTF-8 out is never more than 3 bytes per input byte (UTF-16: 3 per 2), plus the NUL.
	char *o = malloc((len - at) * 3 + 1);
	if (o == NULL) {
		say(why, why_cap, "out of memory", 0);
		return DXR_TERMS_ENC_NONE;
	}
	size_t olen = 0;
	while (at < len) {
		uint32_t cp = 0;
		const size_t start = at;
		if (wide) {
			const bool le = enc == DXR_TERMS_ENC_UTF16LE;
			uint32_t u = le ? (uint32_t)(bytes[at] | (bytes[at + 1] << 8))
			                : (uint32_t)((bytes[at] << 8) | bytes[at + 1]);
			at += 2;
			if (u >= 0xDC00 && u <= 0xDFFF) {
				free(o);
				say(why, why_cap, "an unpaired UTF-16 low surrogate", start);
				return DXR_TERMS_ENC_NONE;
			}
			if (u >= 0xD800 && u <= 0xDBFF) {
				if (at + 2 > len) {
					free(o);
					say(why, why_cap, "an unpaired UTF-16 high surrogate", start);
					return DXR_TERMS_ENC_NONE;
				}
				const uint32_t l = le ? (uint32_t)(bytes[at] | (bytes[at + 1] << 8))
				                      : (uint32_t)((bytes[at] << 8) | bytes[at + 1]);
				if (l < 0xDC00 || l > 0xDFFF) {
					free(o);
					say(why, why_cap, "an unpaired UTF-16 high surrogate", start);
					return DXR_TERMS_ENC_NONE;
				}
				at += 2;
				u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
			}
			cp = u;
		} else {
			const size_t n = get_utf8(bytes + at, len - at, &cp);
			if (n == 0) {
				free(o);
				say(why, why_cap, "not valid UTF-8", start);
				return DXR_TERMS_ENC_NONE;
			}
			at += n;
		}
		if (cp == 0) {
			free(o);
			say(why, why_cap, "a NUL character", start);
			return DXR_TERMS_ENC_NONE;
		}
		if (!shown_as_itself(cp)) {
			free(o);
			say(why, why_cap, "a control character a screen does not show as itself", start);
			return DXR_TERMS_ENC_NONE;
		}
		// A second BOM (U+FEFF) inside the text is a zero-width character: shown as nothing,
		// but it is an ordinary character of the text, so it is kept.
		olen += put_utf8(o + olen, cp);
	}
	o[olen] = '\0';
	if (out != NULL) {
		*out = o;
	} else {
		free(o);
	}
	if (out_len != NULL) {
		*out_len = olen;
	}
	return enc;
}

static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *
dxr_base64_encode(const uint8_t *data, size_t len)
{
	const size_t n = ((len + 2) / 3) * 4;
	char *o = malloc(n + 1);
	if (o == NULL) {
		return NULL;
	}
	size_t j = 0;
	for (size_t i = 0; i < len; i += 3) {
		const uint32_t a = data[i], b = i + 1 < len ? data[i + 1] : 0, c = i + 2 < len ? data[i + 2] : 0;
		const uint32_t v = (a << 16) | (b << 8) | c;
		o[j++] = k_b64[(v >> 18) & 63];
		o[j++] = k_b64[(v >> 12) & 63];
		o[j++] = i + 1 < len ? k_b64[(v >> 6) & 63] : '=';
		o[j++] = i + 2 < len ? k_b64[v & 63] : '=';
	}
	o[j] = '\0';
	return o;
}

static int
b64_val(char ch)
{
	const char *p = ch != '\0' ? strchr(k_b64, ch) : NULL;
	return p != NULL ? (int)(p - k_b64) : -1;
}

bool
dxr_base64_decode(const char *text, uint8_t **out, size_t *out_len)
{
	*out = NULL;
	*out_len = 0;
	if (text == NULL) {
		return false;
	}
	const size_t n = strlen(text);
	if (n % 4 != 0) {
		return false;
	}
	uint8_t *o = malloc(n / 4 * 3 + 1);
	if (o == NULL) {
		return false;
	}
	size_t j = 0;
	for (size_t i = 0; i < n; i += 4) {
		const bool last = i + 4 == n;
		int v[4];
		int pad = 0;
		for (int k = 0; k < 4; k++) {
			const char ch = text[i + k];
			if (ch == '=' && last && k >= 2) {
				v[k] = 0;
				pad++;
				continue;
			}
			v[k] = pad > 0 ? -1 : b64_val(ch); // nothing but '=' after a '='
			if (v[k] < 0) {
				free(o);
				return false;
			}
		}
		const uint32_t x =
		    ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) | ((uint32_t)v[2] << 6) | (uint32_t)v[3];
		// Canonical: the bits a padded group drops must be zero.
		if ((pad == 1 && (x & 0xFF) != 0) || (pad == 2 && (x & 0xFFFF) != 0)) {
			free(o);
			return false;
		}
		o[j++] = (uint8_t)(x >> 16);
		if (pad < 2) {
			o[j++] = (uint8_t)(x >> 8);
		}
		if (pad < 1) {
			o[j++] = (uint8_t)x;
		}
	}
	*out = o;
	*out_len = j;
	return true;
}

void
dxr_terms_requires(char *out, size_t cap, const char *who, const char *name)
{
	if (out == NULL || cap == 0) {
		return;
	}
	if (name == NULL || name[0] == '\0') {
		name = "a prerequisite";
	}
	bool same = who == NULL || who[0] == '\0';
	if (!same) {
		size_t i = 0;
		for (; who[i] != '\0' && name[i] != '\0'; i++) {
			char a = who[i], b = name[i];
			a = (a >= 'A' && a <= 'Z') ? (char)(a - 'A' + 'a') : a;
			b = (b >= 'A' && b <= 'Z') ? (char)(b - 'A' + 'a') : b;
			if (a != b) {
				break;
			}
		}
		same = who[i] == '\0' && name[i] == '\0';
	}
	if (same) {
		(void)snprintf(out, cap, "%s's licence must be accepted", name);
	} else {
		(void)snprintf(out, cap, "%s requires accepting %s's licence", who, name);
	}
}
