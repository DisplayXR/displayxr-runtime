// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  EDID-based display identification: enumerate monitors and read
 *         manufacturer/product IDs for vendor display detection.
 * @ingroup aux_os
 *
 * Windows: reads EDID from the registry via SetupAPI, correlates with
 * EnumDisplayMonitors for HMONITOR handles and screen coordinates.
 *
 * Desktop Linux: joins the RandR monitors (`os_display_desktop_enumerate`:
 * placement rect, primary flag) to the DRM connectors in sysfs
 * (`/sys/class/drm/card*-*`: EDID blob, status), see
 * `os_display_edid_linux.h` for the join rules. With no reachable X server
 * (pure Wayland) the records come from DRM alone and carry
 * @ref os_display_edid_monitor::origin_unknown.
 *
 * macOS: one record per active CoreGraphics display (`CGGetActiveDisplayList`,
 * mirrors folded), placed in POINTS in the top-down global display space
 * (`CGDisplayBounds` — the space windows are placed in, as on the other
 * platforms), with the backing-pixel mode in
 * @ref os_display_edid_monitor::native_width. Identity comes from the raw EDID
 * IOKit publishes when one matches the display's CoreGraphics vendor/model/
 * serial, else from those CoreGraphics numbers alone. See
 * `os_display_edid_macos.c`.
 *
 * Other platforms (Android): stubs that return zero results.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OS_DISPLAY_EDID_MAX_MONITORS 16

/*!
 * Diagnostic error codes for EDID enumeration.
 * Check diag_error on the list struct to understand failures.
 */
enum os_edid_diag_error
{
	OS_EDID_DIAG_OK = 0,               //!< No error
	OS_EDID_DIAG_NO_GDI_MONITORS = 1,  //!< EnumDisplayMonitors returned 0 monitors
	OS_EDID_DIAG_SETUPDI_FAILED = 2,   //!< SetupDiGetClassDevs failed
	OS_EDID_DIAG_NO_EDID_DATA = 3,     //!< SetupDi found devices but no EDID in registry
	OS_EDID_DIAG_NO_CORRELATION = 4,   //!< Got EDID data but couldn't match to GDI monitors
};

/*!
 * How a monitor's placement record was tied to its EDID (desktop Linux and
 * macOS; Windows leaves @ref OS_EDID_JOIN_NONE).
 */
enum os_display_edid_join
{
	OS_EDID_JOIN_NONE = 0,       //!< No EDID source tied to this monitor.
	OS_EDID_JOIN_NAME = 1,       //!< RandR output name == normalised DRM connector name.
	OS_EDID_JOIN_MM = 2,         //!< Unique match on physical size (mm, with tolerance).
	OS_EDID_JOIN_MODE = 3,       //!< Unique match on pixel mode.
	OS_EDID_JOIN_DRM_ONLY = 4,   //!< No placement source (no X server): DRM record alone.
	OS_EDID_JOIN_RANDR_EDID = 5, //!< The X server's own EDID output property.
	OS_EDID_JOIN_IOKIT_EDID = 6, //!< macOS: an IOKit EDID blob matching the display's CG vendor/model/serial.
	OS_EDID_JOIN_CG_IDS = 7,     //!< macOS: no EDID found; identity from CoreGraphics' vendor/model/serial.
};

/*!
 * EDID-derived identity for a connected monitor.
 */
struct os_display_edid_monitor
{
	uint16_t manufacturer_id; //!< EDID bytes 8-9 (raw, as stored in EDID)
	uint16_t product_id;      //!< EDID bytes 10-11 (raw, as stored in EDID)
	int32_t screen_left;      //!< Monitor left edge in virtual screen coords
	int32_t screen_top;       //!< Monitor top edge in virtual screen coords
	uint32_t pixel_width;     //!< Monitor width in pixels (current mode)
	uint32_t pixel_height;    //!< Monitor height in pixels (current mode)
	uint32_t refresh_hz;      //!< Current refresh rate in Hz
	bool is_primary;          //!< True if this is the primary monitor
	void *hmonitor;           //!< HMONITOR on Windows, NULL elsewhere

	/*!
	 * @name Runtime-private extras (physical size, serial: Windows, desktop Linux, macOS; the rest: Linux, macOS)
	 *
	 * Not plug-in ABI: @ref xrt_display_descriptor is built from the fields
	 * above and is unchanged. These feed `displayxr-cli displays`, the
	 * monitor id, and the runtime's own panel matching.
	 * @{
	 */
	uint32_t serial_number;         //!< EDID bytes 12-15 (little-endian); 0 = none.
	uint32_t physical_width_mm;     //!< Detailed-timing mm, else bytes 21 x 10, else RandR; 0 = unknown.
	uint32_t physical_height_mm;    //!< As above, bytes 22 x 10.
	uint32_t native_width;          //!< The connector's device mode (may differ from pixel_width
	uint32_t native_height;         //!< under a scaled X screen; macOS: the mode's backing pixels,
	                                //!< pixel_width being points); 0 = unknown.
	uint32_t preferred_width;       //!< The panel-native mode, when known (native_width is then the
	uint32_t preferred_height;      //!< CURRENT mode): desktop Linux = the compositor's preferred
	                                //!< mode; macOS = the panel's pixel grid; 0 = unknown.
	char connector[32];             //!< DRM connector, e.g. "card1-HDMI-A-1"; "" = unknown.
	char output_name[64];           //!< RandR output name, e.g. "HDMI-1"; macOS: the display UUID
	                                //!< (= os_display_desktop_info::device_name); "" = none.
	char display_name[64];          //!< Human-readable model name (EDID 0xFC descriptor, else the
	                                //!< OS's); macOS only today; "" = unknown.
	bool origin_unknown;            //!< screen_left/top are NOT a desktop position (DRM-only record).
	//! Desktop Linux: screen_left/top/pixel size were synthesised from the
	//! compositor's layout because the process had no X11 display to ask
	//! (os_display_desktop_info::rect_source COMPOSITOR).
	bool origin_from_compositor;
	enum os_display_edid_join join; //!< How the EDID was tied to the placement record.
	//! The OS's own handle for the output this boot (macOS: the CGDirectDisplayID,
	//! renumbered on replug); 0 = none. Not part of the monitor id.
	uint64_t platform_id;

	/*! @} */
};

/*!
 * List of all connected monitors with EDID data.
 */
struct os_display_edid_list
{
	uint32_t count;
	struct os_display_edid_monitor monitors[OS_DISPLAY_EDID_MAX_MONITORS];

	// Diagnostic fields (set on both success and failure for debugging)
	enum os_edid_diag_error diag_error; //!< What went wrong (0 = OK)
	uint32_t diag_gdi_count;            //!< Number of GDI monitors found
	uint32_t diag_setupdi_count;        //!< Number of SetupDi monitor devices enumerated
	uint32_t diag_edid_read_count;      //!< Number of EDID blobs successfully read
	uint32_t diag_displayconfig_count;  //!< Monitors recovered via the DisplayConfig fallback
	uint32_t diag_win32_error;          //!< GetLastError() value if SetupDi failed
	char diag_gdi_device_ids[OS_DISPLAY_EDID_MAX_MONITORS][256]; //!< GDI device ID strings
};

/*!
 * Enumerate all connected monitors and read their EDID data.
 *
 * On Windows, uses SetupAPI to read EDID from the registry and
 * correlates with EnumDisplayMonitors for HMONITOR handles.
 * On desktop Linux, joins RandR monitors to DRM sysfs connectors.
 * On macOS, walks the active CoreGraphics displays and reads EDID via IOKit.
 * On other platforms, sets count to 0.
 *
 * @param[out] out_list  Receives the enumerated monitors.
 * @return true if at least one monitor was enumerated.
 */
bool
os_display_edid_enumerate(struct os_display_edid_list *out_list);

/*!
 * Find the first monitor matching any entry in a vendor's EDID table.
 *
 * Each table entry is a {manufacturer_id, product_id} pair.
 *
 * @param list       Previously enumerated monitor list.
 * @param table      Array of {manufacturer_id, product_id} pairs.
 * @param table_len  Number of entries in table.
 * @return Pointer to the first matching monitor, or NULL if none found.
 */
const struct os_display_edid_monitor *
os_display_edid_find_in_table(const struct os_display_edid_list *list,
                              const uint16_t table[][2],
                              uint32_t table_len);

/*!
 * Short name of a join method ("name", "mm", "mode", "drm-only", "none"), for
 * logs and `displayxr-cli displays`. Never NULL.
 */
static inline const char *
os_display_edid_join_str(enum os_display_edid_join join)
{
	switch (join) {
	case OS_EDID_JOIN_NAME: return "name";
	case OS_EDID_JOIN_MM: return "mm";
	case OS_EDID_JOIN_MODE: return "mode";
	case OS_EDID_JOIN_DRM_ONLY: return "drm-only";
	case OS_EDID_JOIN_RANDR_EDID: return "randr-edid";
	case OS_EDID_JOIN_IOKIT_EDID: return "iokit-edid";
	case OS_EDID_JOIN_CG_IDS: return "cg-ids";
	case OS_EDID_JOIN_NONE:
	default: return "none";
	}
}

#ifdef __cplusplus
}
#endif
