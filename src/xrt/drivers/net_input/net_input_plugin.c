// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Plug-in entry point for the network-fed input provider.
 *
 * Implements @ref xrt_input_plugin_negotiate_fn_t (ADR-034 / #823) for
 * net_input. Probe always succeeds (the transport is a loopback listen
 * socket we can only meaningfully claim at create time); if binding the
 * port fails at `create_devices`, the builder falls back to qwerty.
 *
 * net_input is opt-in: nothing registers it by default. Register it
 * explicitly (`register_dev_plugin.bat input <dll>` on Windows, an
 * `NNN-net-input-input-provider.json` manifest on POSIX) when an
 * external feeder process supplies the tracking.
 *
 * Settings (ADR-054 decision 7, read through the host iface only —
 * `displayxr-cli input options net-input`):
 *
 *   - `NAVIGATION` (bool, default 0): create the navigation device (the
 *     rig role, discovery spec §4b) fed by NAV messages, INSTEAD of the
 *     left/right controllers. Unset/0 = exactly the controllers-only
 *     provider this was before NAV existed.
 *   - `PORT` (int, default @ref NET_INPUT_DEFAULT_PORT): the loopback port.
 *
 * @author David Fattal
 * @ingroup drv_net_input
 */

#include "xrt/xrt_device.h"
#include "xrt/xrt_input_plugin.h"
#include "xrt/xrt_results.h"

#include "xrt/xrt_component_settings.h"

#include "util/u_logging.h"

#include "net_input_interface.h"
#include "net_input_proto.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * Settings.
 *
 */

#define NET_INPUT_ID "net-input"

static const struct xrt_component_setting_desc g_descs[] = {
    {"NAVIGATION", XRT_COMPONENT_SETTING_TYPE_BOOL, "0",
     "drive the rig (virtual camera, ADR-034 Amendment 4) from the feeder's NAV messages: creates ONE navigation "
     "device and NO controllers (STATE messages are then ignored). 0 = the left/right controllers only"},
    {"PORT", XRT_COMPONENT_SETTING_TYPE_INT, "9427", "loopback TCP port the feeder connects to (1..65535)"},
};

static xrt_component_get_setting_fn_t g_get_setting = NULL;

static uint32_t
net_input_describe_settings(const struct xrt_component_setting_desc **out_descs)
{
	if (out_descs != NULL) {
		*out_descs = g_descs;
	}
	return (uint32_t)(sizeof(g_descs) / sizeof(g_descs[0]));
}

static void
net_input_settings_bind(const struct xrt_input_plugin_host_iface *host)
{
	g_get_setting = NULL;
	if (host == NULL) {
		return;
	}
	// Carved from reserved[]: an older runtime leaves it NULL, and a runtime
	// older than the slot has a struct_size that does not even cover it.
	if (host->struct_size >=
	    offsetof(struct xrt_input_plugin_host_iface, get_setting) + sizeof(host->get_setting)) {
		g_get_setting = host->get_setting;
	}
}

static bool
net_input_setting(const char *key, char *buf, size_t cap)
{
	buf[0] = '\0';
	if (g_get_setting == NULL) {
		return false;
	}
	if (g_get_setting(NET_INPUT_ID, key, buf, (uint32_t)cap) && buf[0] != '\0') {
		return true;
	}
	buf[0] = '\0';
	return false;
}

static bool
net_input_setting_on(const char *key)
{
	char v[32];
	if (!net_input_setting(key, v, sizeof(v))) {
		return false;
	}
	return strcmp(v, "0") != 0 && strcmp(v, "false") != 0 && strcmp(v, "no") != 0 && strcmp(v, "off") != 0;
}

static uint16_t
net_input_setting_port(void)
{
	char v[32];
	if (!net_input_setting("PORT", v, sizeof(v))) {
		return 0; // default
	}
	char *end = NULL;
	long port = strtol(v, &end, 10);
	if (end == v || port < 1 || port > 65535) {
		U_LOG_W("net_input: PORT='%s' is not 1..65535 - using %u.", v, NET_INPUT_DEFAULT_PORT);
		return 0;
	}
	return (uint16_t)port;
}


/*
 *
 * Vtable callbacks.
 *
 */

static xrt_result_t
net_input_plugin_probe(struct xrt_input_plugin_instance **out_inst)
{
	*out_inst = NULL;
	return XRT_SUCCESS;
}

static xrt_result_t
net_input_plugin_create_devices(struct xrt_input_plugin_instance *inst,
                                struct xrt_device **out_devices,
                                uint32_t max_count,
                                uint32_t *out_count)
{
	(void)inst;

	// Read at create time, so a settings write reaches the next session /
	// service start (the options contract's "when it applies").
	const bool navigation = net_input_setting_on("NAVIGATION");
	return net_input_create_devices(net_input_setting_port(), navigation, out_devices, max_count, out_count);
}

static void
net_input_plugin_destroy(struct xrt_input_plugin_instance *inst)
{
	(void)inst;
	/* Hub teardown rides the devices' refcounted destroy. */
}

static enum xrt_input_provider_presence
net_input_plugin_get_presence(struct xrt_input_plugin_instance *inst)
{
	(void)inst;
	return net_input_get_presence();
}


/*
 *
 * Vtable.
 *
 */

static struct xrt_input_plugin_iface g_net_input_iface = {
    .struct_size = sizeof(struct xrt_input_plugin_iface),
    .reserved_0 = 0,

    .id = "net-input",
    .display_name = "DisplayXR Network Input",
    .vendor = "DisplayXR",
    .version = NULL,

    .probe = net_input_plugin_probe,
    .create_devices = net_input_plugin_create_devices,
    .destroy = net_input_plugin_destroy,

    .get_presence = net_input_plugin_get_presence,
    .describe_settings = net_input_describe_settings,
};


/*
 *
 * Entry point.
 *
 */

XRT_INPUT_PLUGIN_EXPORT xrt_result_t
xrtInputPluginNegotiate(uint32_t runtime_api_version,
                        const struct xrt_input_plugin_host_iface *host,
                        struct xrt_input_plugin_iface **out_iface,
                        uint32_t *out_plugin_api_version)
{
	*out_plugin_api_version = XRT_INPUT_PLUGIN_API_VERSION_CURRENT;

	if (runtime_api_version != XRT_INPUT_PLUGIN_API_VERSION_CURRENT) {
		*out_iface = NULL;
		return XRT_ERROR_PROBER_NOT_SUPPORTED;
	}

	net_input_settings_bind(host);

	*out_iface = &g_net_input_iface;
	return XRT_SUCCESS;
}
