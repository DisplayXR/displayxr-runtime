// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The conversion host's macOS GPU lane (conv_host_iosurface.h).
 * @ingroup targets
 */

#include "conv_host_iosurface.h"

#include "xrt/xrt_conversion_plugin.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>

//! The surface's pixel format and bytes per texel for @p conv_fmt; false if none.
static bool
fourcc_of(uint32_t conv_fmt, int32_t *out_fourcc, int32_t *out_bpt)
{
	switch (conv_fmt) {
	case XRT_CONV_FMT_RGBA8_UNORM:
	case XRT_CONV_FMT_RGBA8_SRGB: *out_fourcc = 'RGBA'; *out_bpt = 4; return true;
	case XRT_CONV_FMT_BGRA8_UNORM:
	case XRT_CONV_FMT_BGRA8_SRGB: *out_fourcc = 'BGRA'; *out_bpt = 4; return true;
	case XRT_CONV_FMT_R8_UNORM: *out_fourcc = 'L008'; *out_bpt = 1; return true;
	case XRT_CONV_FMT_R16_UNORM: *out_fourcc = 'L016'; *out_bpt = 2; return true;
	case XRT_CONV_FMT_R16_FLOAT: *out_fourcc = 'L00h'; *out_bpt = 2; return true;
	case XRT_CONV_FMT_R32_FLOAT: *out_fourcc = 'L00f'; *out_bpt = 4; return true;
	case XRT_CONV_FMT_RGBA16_FLOAT: *out_fourcc = 'RGhA'; *out_bpt = 8; return true;
	default: return false;
	}
}

static CFNumberRef
cf_i32(int32_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
}

void *
conv_host_iosurface_create(uint32_t conv_fmt, uint32_t w, uint32_t h, uint32_t *out_id, uint64_t *out_bytes)
{
	int32_t fourcc = 0;
	int32_t bpt = 0;
	if (w == 0 || h == 0 || w > INT32_MAX || h > INT32_MAX || !fourcc_of(conv_fmt, &fourcc, &bpt)) {
		return NULL;
	}
	// kIOSurfaceIsGlobal: the service opens it by ID (conv_host_wire.h).
	CFStringRef keys[5] = {CFSTR("IOSurfaceWidth"), CFSTR("IOSurfaceHeight"), CFSTR("IOSurfaceBytesPerElement"),
	                       CFSTR("IOSurfacePixelFormat"), CFSTR("IOSurfaceIsGlobal")};
	CFNumberRef nums[4] = {cf_i32((int32_t)w), cf_i32((int32_t)h), cf_i32(bpt), cf_i32(fourcc)};
	CFTypeRef values[5] = {nums[0], nums[1], nums[2], nums[3], kCFBooleanTrue};
	CFDictionaryRef props = CFDictionaryCreate(NULL, (const void **)keys, (const void **)values, 5,
	                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (int i = 0; i < 4; i++) {
		CFRelease(nums[i]);
	}
	if (props == NULL) {
		return NULL;
	}
	IOSurfaceRef s = IOSurfaceCreate(props);
	CFRelease(props);
	if (s == NULL) {
		return NULL;
	}
	*out_id = IOSurfaceGetID(s);
	*out_bytes = (uint64_t)IOSurfaceGetAllocSize(s);
	return (void *)s;
}

void *
conv_host_iosurface_lookup(uint64_t id, uint32_t conv_fmt, uint32_t w, uint32_t h)
{
	int32_t fourcc = 0;
	int32_t bpt = 0;
	if (id == 0 || id > UINT32_MAX || !fourcc_of(conv_fmt, &fourcc, &bpt)) {
		return NULL;
	}
	IOSurfaceRef s = IOSurfaceLookup((IOSurfaceID)id);
	if (s == NULL) {
		return NULL;
	}
	// The service is the more trusted side, but a stale ID can name a surface
	// someone else made since: check it is the one described.
	if (IOSurfaceGetWidth(s) != w || IOSurfaceGetHeight(s) != h || IOSurfaceGetPlaneCount(s) != 0 ||
	    IOSurfaceGetBytesPerElement(s) != (size_t)bpt) {
		CFRelease(s);
		return NULL;
	}
	return (void *)s;
}

void
conv_host_iosurface_release(void *surface)
{
	if (surface != NULL) {
		CFRelease((IOSurfaceRef)surface);
	}
}
