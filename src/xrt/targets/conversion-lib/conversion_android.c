// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  libdisplayxr-conversion.so: the conversion core of the runtime
 *         APK's `:conversion` process (ADR-053 decision 5, P5), behind
 *         ConversionService.kt.
 *
 * One core per device, not per app: every `:dxrN` satellite and in-process
 * session binds `:conversion` (signature permission), gets one end of a
 * socketpair from `IConversion.connect`, and speaks the conversion link
 * (conversion/conv_link_wire.h) on it. This file owns the core, the
 * providers and the link server:
 *
 *  - providers: `libdxrc<NNN>_<id>.so` next to this library (the APK's
 *    jniLibs/<abi>/), found and negotiated by the shared conversion loader,
 *    probed and registered in the core in this process (on Android the
 *    in-service / satellite distinction collapses: this process IS the host);
 *  - images: CPU in v1 (the core's allocator below); buffers on the link are
 *    AHardwareBuffers (conv_link_buffer_ahb.c);
 *  - settings: a provider's `get_setting(KEY)` reads the
 *    `debug.xrt.DXR_CONV_<ID>_<KEY>` property (the component loader's env
 *    tier, which on Android is the debug.xrt.* properties), e.g.
 *    `adb shell setprop debug.xrt.DXR_CONV_SIM_CONVERSION_ENABLE 1`.
 *
 * Not here yet (android-lift.md, next slices): a GPU allocator (AHB-backed
 * VkImages), the client side in `:dxrN`, the model store, the describe cache.
 *
 * @ingroup targets
 */

#include "conversion/conv_core.h"
#include "conversion/conv_link_server.h"
#include "conversion/conv_registry.h"
#include "conversion/conv_stream.h"

#include "target_component_loader.h"
#include "target_conv_status.h"
#include "target_conversion_plugin_loader.h"

#include "util/u_logging.h"

#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

//! Providers this process can host (each needs its own host iface slot).
#define HOST_SLOTS 4

static struct
{
	pthread_mutex_t mtx;
	bool started;
	bool failed;
	struct conv_core *core;
	struct conv_link_server *srv;
	struct xrt_conversion_plugin_entry *entries;
	int entry_count;
	int registered;
	char cache_dir[256];
} g = {.mtx = PTHREAD_MUTEX_INITIALIZER};


/*
 *
 * The core's CPU allocator (v1).
 *
 */

static uint32_t
bpp_of(uint32_t fmt)
{
	switch (fmt) {
	case XRT_CONV_FMT_R8_UNORM: return 1;
	case XRT_CONV_FMT_R16_FLOAT:
	case XRT_CONV_FMT_R16_UNORM: return 2;
	case XRT_CONV_FMT_RGBA16_FLOAT: return 8;
	default: return 4;
	}
}

static bool
cpu_alloc(void *ud, const struct conv_image_request *req, struct xrt_conv_image *out)
{
	(void)ud;
	static uint64_t s_key = 0;
	const uint32_t layers = req->array_layers != 0 ? req->array_layers : 1;
	const uint64_t size = (uint64_t)req->width * req->height * bpp_of(req->format) * layers;
	if (size == 0 || size > (uint64_t)1 << 31) {
		return false;
	}
	void *p = calloc(1, (size_t)size);
	if (p == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->memory_kind = XRT_CONV_MEM_CPU;
	out->cpu_ptr = p;
	out->byte_size = size;
	out->width = req->width;
	out->height = req->height;
	out->format = req->format;
	out->row_stride = req->width * bpp_of(req->format);
	out->import_key = __atomic_add_fetch(&s_key, 1, __ATOMIC_RELAXED);
	return true;
}

static void
cpu_free(void *ud, struct xrt_conv_image *img)
{
	(void)ud;
	free(img->cpu_ptr);
	img->cpu_ptr = NULL;
}


/*
 *
 * Per-provider host ifaces (the iface's callbacks carry no provider context,
 * so one trampoline per slot, as the desktop service does).
 *
 */

static char g_slot_id[HOST_SLOTS][64];
static struct xrt_conversion_plugin_host_iface g_hosts[HOST_SLOTS];

static bool
slot_get_setting(int slot, const char *key, char *buf, uint32_t buf_size)
{
	if (g_slot_id[slot][0] == '\0') {
		return false;
	}
	return target_component_get_setting(target_conversion_plugin_component_class(), g_slot_id[slot], key, buf,
	                                    buf_size, NULL);
}

static bool
slot_get_path(int slot, uint32_t kind, char *buf, uint32_t buf_size)
{
	if (buf == NULL || buf_size == 0) {
		return false;
	}
	buf[0] = '\0';
	if (g.cache_dir[0] == '\0' || g_slot_id[slot][0] == '\0' ||
	    (kind != XRT_CONV_PATH_SCRATCH && kind != XRT_CONV_PATH_LOGS)) {
		return false; // no model store on Android yet
	}
	char base[300];
	(void)snprintf(base, sizeof(base), "%s/conversion", g.cache_dir);
	(void)mkdir(base, 0700);
	const int n = snprintf(buf, buf_size, "%s/%s", base, g_slot_id[slot]);
	if (n <= 0 || (uint32_t)n >= buf_size) {
		buf[0] = '\0';
		return false;
	}
	(void)mkdir(buf, 0700);
	return true;
}

#define SLOT_FNS(N)                                                                                                    \
	static bool slot##N##_get_setting(const char *k, char *b, uint32_t s)                                          \
	{                                                                                                              \
		return slot_get_setting(N, k, b, s);                                                                   \
	}                                                                                                              \
	static bool slot##N##_get_path(uint32_t kind, char *b, uint32_t s)                                             \
	{                                                                                                              \
		return slot_get_path(N, kind, b, s);                                                                   \
	}
SLOT_FNS(0)
SLOT_FNS(1)
SLOT_FNS(2)
SLOT_FNS(3)

static bool (*const k_get_setting[HOST_SLOTS])(const char *, char *, uint32_t) = {slot0_get_setting, slot1_get_setting,
                                                                                  slot2_get_setting, slot3_get_setting};
static bool (*const k_get_path[HOST_SLOTS])(uint32_t, char *, uint32_t) = {slot0_get_path, slot1_get_path,
                                                                           slot2_get_path, slot3_get_path};

//! A host for @p e (slots are never reused: a provider keeps its pointer). NULL = out of slots.
static const struct xrt_conversion_plugin_host_iface *
host_for(const struct xrt_conversion_plugin_entry *e)
{
	for (int i = 0; i < HOST_SLOTS; i++) {
		if (g_slot_id[i][0] == '\0') {
			(void)snprintf(g_slot_id[i], sizeof(g_slot_id[i]), "%s", e->id);
			g_hosts[i] = *target_conversion_plugin_default_host();
			g_hosts[i].get_setting = k_get_setting[i];
			g_hosts[i].get_path = k_get_path[i];
			return &g_hosts[i];
		}
	}
	return NULL;
}


/*
 *
 * Providers.
 *
 */

static void
register_entry(struct xrt_conversion_plugin_entry *e)
{
	struct conv_provider_desc d;
	memset(&d, 0, sizeof(d));
	d.id = e->id;
	d.probe_order = e->probe_order;
	d.supersedes = e->supersedes;
	d.binary_path = e->binary_path;
	d.hosting = CONV_HOSTING_IN_SERVICE;
	struct stat sb;
	if (e->binary_path[0] != '\0' && stat(e->binary_path, &sb) == 0) {
		d.binary_size = (uint64_t)sb.st_size;
		d.binary_mtime = (uint64_t)sb.st_mtime;
	}

	if (e->status == XRT_CONV_LOAD_NOT_LOADED) {
		const struct xrt_conversion_plugin_host_iface *host = host_for(e);
		if (host == NULL) {
			U_LOG_W("[conversion] provider %s: no host slot left (%d max); not loaded", e->id, HOST_SLOTS);
		} else {
			(void)target_conversion_plugin_negotiate_one(e, host);
		}
	}
	d.enabled = e->enabled && e->status == XRT_CONV_LOAD_NEGOTIATED;
	if (e->status == XRT_CONV_LOAD_NEGOTIATED) {
		struct xrt_conversion_plugin_instance *inst = NULL;
		xrt_result_t pr = XRT_SUCCESS;
		if (XRT_CONV_IFACE_HAS(e->iface, probe) && e->iface->probe != NULL) {
			pr = e->iface->probe(&inst);
		}
		if (pr == XRT_SUCCESS) {
			d.iface = e->iface;
			d.inst = inst;
		} else {
			// The sim provider declines here unless its ENABLE setting is 1.
			d.enabled = false;
			U_LOG_W("[conversion] provider %s: probe returned %d; listed, not used", e->id, (int)pr);
		}
	}
	if (conv_core_add_provider(g.core, &d) >= 0 && d.enabled) {
		g.registered++;
	}
}

static bool
start_locked(const char *cache_dir)
{
	if (g.started || g.failed) {
		return g.started;
	}
	(void)snprintf(g.cache_dir, sizeof(g.cache_dir), "%s", cache_dir != NULL ? cache_dir : "");

	const char *ks = target_conv_kill_switch();
	if (ks != NULL) {
		U_LOG_W("[conversion] %s=0: no conversion service (kill switch)", ks);
		g.failed = true;
		return false;
	}

	struct conv_core_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.alloc.alloc = cpu_alloc;
	cfg.alloc.free = cpu_free;
	cfg.eyes_max_age_ns = 2ull * 1000ull * 1000ull * 1000ull;
	cfg.rear_cap_m = -1.0f;
	if (conv_core_create(&cfg, &g.core) != XRT_SUCCESS) {
		U_LOG_E("[conversion] conv_core_create failed");
		g.failed = true;
		return false;
	}

	g.entries = (struct xrt_conversion_plugin_entry *)calloc(XRT_CONV_LOADER_MAX_ENTRIES, sizeof(*g.entries));
	if (g.entries != NULL) {
		g.entry_count = target_conversion_plugin_enumerate(g.entries, XRT_CONV_LOADER_MAX_ENTRIES);
		for (int i = 0; i < g.entry_count; i++) {
			register_entry(&g.entries[i]);
		}
	}

	struct conv_link_server_config sc;
	memset(&sc, 0, sizeof(sc));
	sc.core = g.core;
	sc.buffers = conv_link_buffer_ahb_ops();
	sc.first_client_id = 1;
	if (conv_link_server_create(&sc, &g.srv) != XRT_SUCCESS) {
		U_LOG_E("[conversion] conv_link_server_create failed");
		conv_core_destroy(&g.core);
		g.failed = true;
		return false;
	}
	g.started = true;
	U_LOG_W("[conversion] :conversion up: %d provider(s) found, %d usable", g.entry_count, g.registered);
	return true;
}


/*
 *
 * JNI (org.freedesktop.monado.openxr_runtime.ConversionNative).
 *
 */

JNIEXPORT jboolean JNICALL
Java_org_freedesktop_monado_openxr_1runtime_ConversionNative_nativeStart(JNIEnv *env, jclass clazz, jstring cache_dir)
{
	(void)clazz;
	const char *dir = cache_dir != NULL ? (*env)->GetStringUTFChars(env, cache_dir, NULL) : NULL;
	pthread_mutex_lock(&g.mtx);
	const bool ok = start_locked(dir);
	pthread_mutex_unlock(&g.mtx);
	if (dir != NULL) {
		(*env)->ReleaseStringUTFChars(env, cache_dir, dir);
	}
	return ok ? JNI_TRUE : JNI_FALSE;
}

/*!
 * Serve one end of a connection's socketpair. Takes ownership of @p fd (a
 * ParcelFileDescriptor.detachFd()). Returns 0, or a negative xrt_result_t.
 */
JNIEXPORT jint JNICALL
Java_org_freedesktop_monado_openxr_1runtime_ConversionNative_nativeServe(JNIEnv *env, jclass clazz, jint fd)
{
	(void)env;
	(void)clazz;
	pthread_mutex_lock(&g.mtx);
	struct conv_link_server *srv = g.started ? g.srv : NULL;
	pthread_mutex_unlock(&g.mtx);
	if (srv == NULL) {
		if (fd >= 0) {
			close(fd);
		}
		return (jint)XRT_ERROR_IPC_FAILURE;
	}
	return (jint)conv_link_server_serve(srv, (int)fd);
}

//! One line for logcat / dumpsys: providers and live connections.
JNIEXPORT jstring JNICALL
Java_org_freedesktop_monado_openxr_1runtime_ConversionNative_nativeSummary(JNIEnv *env, jclass clazz)
{
	(void)clazz;
	char line[512];
	pthread_mutex_lock(&g.mtx);
	int n = snprintf(line, sizeof(line), "started=%d providers=%d usable=%d connections=%u", g.started ? 1 : 0,
	                 g.entry_count, g.registered, g.srv != NULL ? conv_link_server_connection_count(g.srv) : 0u);
	for (int i = 0; i < g.entry_count && n > 0 && (size_t)n < sizeof(line); i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " [%s %s]", g.entries[i].id,
		              target_conversion_plugin_status_str(g.entries[i].status));
	}
	pthread_mutex_unlock(&g.mtx);
	return (*env)->NewStringUTF(env, line);
}
