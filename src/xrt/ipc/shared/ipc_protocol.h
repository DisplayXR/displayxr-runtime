// Copyright 2020-2024 Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Common protocol definition.
 * @author Pete Black <pblack@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup ipc_shared
 */

#pragma once

#include "xrt/xrt_lift.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_compiler.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_space.h"
#include "xrt/xrt_tracking.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_display_status.h"
#include "xrt/xrt_conv_wire.h"
#include "xrt/xrt_stereo_camera.h"
#include "xrt/xrt_share_link.h"
#include "xrt/xrt_screen.h"
#include "xrt/xrt_input_selection.h"
#include "xrt/xrt_config_build.h"

#include <assert.h>
#include <stddef.h>
#include <sys/types.h>


#define IPC_CRED_SIZE 1    // auth not implemented
#define IPC_BUF_SIZE 1024  // must be >= largest message length in bytes

// ADR-053 (#2005): the conv_* wire family sizes every message against this
// (xrt_conv_wire.h asserts each message <= XRT_CONV_WIRE_MSG_MAX_BYTES).
XRT_CONV_ABI_ASSERT(XRT_CONV_WIRE_MSG_MAX_BYTES == IPC_BUF_SIZE, "XRT_CONV_WIRE_MSG_MAX_BYTES != IPC_BUF_SIZE");
#define IPC_MAX_VIEWS 8    // max views we will return configs for
#define IPC_MAX_FORMATS 32 // max formats our server-side compositor supports
#define IPC_MAX_DEVICES 8  // max number of devices we will map using shared mem
#define IPC_MAX_LAYERS XRT_MAX_LAYERS
#define IPC_MAX_SLOTS 128
//! #959: compile-time capacity — sizes the per-client thread/shm-pointer arrays
//! and the on-wire ipc_client_list. It is a fixed ABI bound (client DLL + service
//! map the same shared memory, gated by the git-tag handshake), so it CANNOT be
//! runtime-variable. The number the service actually ADMITS is a separate runtime
//! value (ipc_server::max_clients, read at start from box specs / env), always
//! <= this. On Windows the isms[] entries are per-connect pagefile-backed maps, so
//! a larger bound costs address space, not committed RAM, until clients connect.
#define IPC_MAX_CLIENTS 32

//! #956: hard ceiling on a client-supplied PCM haptic sample count, to bound
//! the server-side alloc (1M samples = 4 MB, far beyond any real buffer).
#define IPC_MAX_HAPTIC_SAMPLES (1u << 20)
#define IPC_MAX_RAW_VIEWS 32 // Max views that we can get, artificial limit.
#define IPC_EVENT_QUEUE_SIZE 32

#define IPC_SHARED_MAX_INPUTS 1024
#define IPC_SHARED_MAX_OUTPUTS 128
#define IPC_SHARED_MAX_BINDINGS 64

// example: v21.0.0-560-g586d33b5
#define IPC_VERSION_NAME_LEN 64

#if defined(XRT_OS_WINDOWS) && !defined(XRT_ENV_MINGW)
typedef int pid_t;
#endif

/*
 *
 * Shared memory structs.
 *
 */

/*!
 * A tracking in the shared memory area.
 *
 * @ingroup ipc
 */
struct ipc_shared_tracking_origin
{
	//! For debugging.
	char name[XRT_TRACKING_NAME_LEN];

	//! What can the state tracker expect from this tracking system.
	enum xrt_tracking_type type;

	//! Initial offset of the tracking origin.
	struct xrt_pose offset;
};

/*!
 * A binding in the shared memory area.
 *
 * @ingroup ipc
 */
struct ipc_shared_binding_profile
{
	enum xrt_device_name name;

	//! Number of inputs.
	uint32_t input_count;
	//! Offset into the array of pairs where this input bindings starts.
	uint32_t first_input_index;

	//! Number of outputs.
	uint32_t output_count;
	//! Offset into the array of pairs where this output bindings starts.
	uint32_t first_output_index;
};

/*!
 * A device in the shared memory area.
 *
 * @ingroup ipc
 */
struct ipc_shared_device
{
	//! Enum identifier of the device.
	enum xrt_device_name name;
	enum xrt_device_type device_type;

	//! Which tracking system origin is this device attached to.
	uint32_t tracking_origin_index;

	//! A string describing the device.
	char str[XRT_DEVICE_NAME_LEN];

	//! A unique identifier. Persistent across configurations, if possible.
	char serial[XRT_DEVICE_NAME_LEN];

	//! Number of bindings.
	uint32_t binding_profile_count;
	//! 'Offset' into the array of bindings where the bindings starts.
	uint32_t first_binding_profile_index;

	//! Number of inputs.
	uint32_t input_count;
	//! 'Offset' into the array of inputs where the inputs starts.
	uint32_t first_input_index;

	//! Number of outputs.
	uint32_t output_count;
	//! 'Offset' into the array of outputs where the outputs starts.
	uint32_t first_output_index;

	//! The supported fields.
	struct xrt_device_supported supported;
};

/*!
 * Data for a single composition layer.
 *
 * Similar in function to @ref comp_layer
 *
 * @ingroup ipc
 */
struct ipc_layer_entry
{
	//! @todo what is this used for?
	uint32_t xdev_id;

	/*!
	 * Up to two indices of swapchains to use.
	 *
	 * How many are actually used depends on the value of @p data.type
	 */
	uint32_t swapchain_ids[XRT_MAX_VIEWS * 2];

	/*!
	 * All basic (trivially-serializable) data associated with a layer,
	 * aside from which swapchain(s) are used.
	 */
	struct xrt_layer_data data;
};

/*!
 * Render state for a single client, including all layers.
 *
 * @ingroup ipc
 */
struct ipc_layer_slot
{
	struct xrt_layer_frame_data data;
	uint32_t layer_count;
	struct ipc_layer_entry layers[IPC_MAX_LAYERS];
};

/*!
 * A big struct that contains all data that is shared to a client, no pointers
 * allowed in this. To get the inputs of a device you go:
 *
 * ```C++
 * struct xrt_input *
 * helper(struct ipc_shared_memory *ism, uint32_t device_id, uint32_t input)
 * {
 * 	uint32_t index = ism->isdevs[device_id]->first_input_index + input;
 * 	return &ism->inputs[index];
 * }
 * ```
 *
 * @ingroup ipc
 */
struct ipc_shared_memory
{
	/*!
	 * The git revision of the service, used by clients to detect version mismatches.
	 */
	char u_git_tag[IPC_VERSION_NAME_LEN];

	/*!
	 * Number of elements in @ref itracks that are populated/valid.
	 */
	uint32_t itrack_count;

	/*!
	 * @brief Array of shared tracking origin data.
	 *
	 * Only @ref itrack_count elements are populated/valid.
	 */
	struct ipc_shared_tracking_origin itracks[XRT_SYSTEM_MAX_DEVICES];

	/*!
	 * Number of elements in @ref isdevs that are populated/valid.
	 */
	uint32_t isdev_count;

	/*!
	 * @brief Array of shared data per device.
	 *
	 * Only @ref isdev_count elements are populated/valid.
	 */
	struct ipc_shared_device isdevs[XRT_SYSTEM_MAX_DEVICES];

	/*!
	 * Various roles for the devices.
	 */
	struct
	{
		int32_t head;
		int32_t eyes;
		int32_t face;
		int32_t body;

		struct
		{
			struct
			{
				int32_t left;
				int32_t right;
			} unobstructed;

			struct
			{
				int32_t left;
				int32_t right;
			} conforming;
		} hand_tracking;
	} roles;

	struct
	{
		struct
		{
			/*!
			 * Pixel properties of this display, not in absolute
			 * screen coordinates that the compositor sees. So
			 * before any rotation is applied by xrt_view::rot.
			 *
			 * The xrt_view::display::w_pixels &
			 * xrt_view::display::h_pixels become the recommended
			 * image size for this view.
			 *
			 * @todo doesn't account for overfill for timewarp or
			 * distortion?
			 */
			struct
			{
				uint32_t w_pixels;
				uint32_t h_pixels;
			} display;
		} views[XRT_MAX_VIEWS];
		//! Number of valid views
		uint32_t view_count;
		enum xrt_blend_mode blend_modes[XRT_MAX_DEVICE_BLEND_MODES];
		uint32_t blend_mode_count;
		uint32_t rendering_mode_count;
		struct xrt_rendering_mode rendering_modes[XRT_MAX_RENDERING_MODES];
		uint32_t active_rendering_mode_index;
		//! ADR-066 C1: how many entries of @ref rendering_modes are the head's
		//! envelope (its full declared list; >= rendering_mode_count).
		uint32_t rendering_mode_envelope_count;
		//! ADR-066 C1: the head's slot-table generation. Bumped (last, after the
		//! table) when a config switch remaps slot 1; the client re-copies the
		//! table when it moves (ipc_client_hmd's sync hook).
		volatile uint32_t rendering_mode_generation;
		/*!
		 * ADR-047 Amendment 10: the rendering-mode table THIS client's app
		 * is told — its window's screen(s), computed by the service from
		 * where the client's window (or the present-owner window it shares)
		 * is. Invalid = the head's table above stands. Written by the main
		 * loop, @ref effective_table_generation LAST; the client re-reads
		 * when the generation moves (comp_ipc_client_compositor_get_effective_table).
		 */
		struct xrt_effective_mode_table effective_table;
		volatile uint32_t effective_table_generation;
	} hmd;

	struct xrt_input inputs[IPC_SHARED_MAX_INPUTS];

	struct xrt_output outputs[IPC_SHARED_MAX_OUTPUTS];

	struct ipc_shared_binding_profile binding_profiles[IPC_SHARED_MAX_BINDINGS];
	struct xrt_binding_input_pair input_pairs[IPC_SHARED_MAX_INPUTS];
	struct xrt_binding_output_pair output_pairs[IPC_SHARED_MAX_OUTPUTS];

	struct ipc_layer_slot slots[IPC_MAX_SLOTS];

	uint64_t startup_timestamp;
	struct xrt_plane_detector_begin_info_ext plane_begin_info_ext;
};

/*!
 * Initial info from a client when it connects.
 */
struct ipc_client_description
{
	pid_t pid;
	struct xrt_application_info info;
};

/*!
 * browser#103 RC-1: a client's declaration of WHICH PROCESS this connection
 * really belongs to.
 *
 * Sent as the FIRST message of an adopted connection, before
 * `ipc_client_setup_shm` transfers any handle. It exists because on Windows the
 * server derives both the handle-duplication target and the peer's integrity
 * level from `GetNamedPipeClientProcessId`, i.e. from whoever OPENED the pipe —
 * which under a brokered handle (see `ipc_client_connection_adopt_handle`) is
 * NOT the process running the client library. Left uncorrected, shared memory,
 * the woven texture and the fence would all be duplicated into the broker.
 *
 * The pipe opener is the AUTHORISER; @p target_pid is the PEER. The server
 * accepts only when the opener's integrity level is at least the declared
 * target's — delegation downward (a Medium browser to its own Low sandboxed
 * child) is allowed, escalation upward never is.
 *
 * A client that does not send this is treated exactly as before. A declaration
 * the server refuses is likewise not fatal: the connection continues with
 * opener attribution.
 *
 * `int64_t` rather than `pid_t`/`DWORD` so the wire width is fixed and the
 * struct needs no platform typedefs (see the MinGW portability rules).
 */
struct ipc_peer_declaration
{
	//! The process the server should duplicate handles into and attribute this
	//! connection to. Must be > 0.
	int64_t target_pid;

	//! Reserved for future use, must be 0.
	uint32_t flags;

	uint32_t _pad;
};

struct ipc_client_list
{
	uint32_t ids[IPC_MAX_CLIENTS];
	uint32_t id_count;
};

/*!
 * XR_DXR_input_providers (ADR-034 Amendment 5, #2181): the provider id an
 * `input_set_provider_preference` names ("" = back to the default walk). A
 * struct so the generator copies the fixed array by value.
 *
 * The connection is the client: nothing here identifies it. The service keys
 * the per-app pin on the executable it resolved from the PEER process at
 * accept (`ipc_client_state::input_exe_basename`).
 *
 * @ingroup ipc
 */
struct ipc_input_provider_id
{
	char id[XRT_INPUT_PROVIDER_ID_SIZE];
};

// One enumeration page is one reply: result + page must fit the message buffer.
static_assert(sizeof(struct xrt_input_provider_page) + 16 <= IPC_BUF_SIZE,
              "xrt_input_provider_page no longer fits one IPC reply — lower XRT_INPUT_PROVIDER_PAGE_MAX");

/*!
 * XR_DXR_workspace_file_dialog wire format. Flat IPC translation of
 * XrFilePickerInfoDXR — no OpenXR-type dependency in IPC headers, no
 * pointer chasing (the proto generator copies by value).
 *
 * Wire-side budgets are tighter than the public XR_MAX_FILE_PICKER_*_EXT
 * limits so the whole struct fits inside a single IPC_BUF_SIZE
 * (1024 byte) RPC message. The OXR translation truncates user-supplied
 * paths/titles that exceed the wire budget and returns
 * XR_ERROR_PATH_FORMAT_INVALID to the caller. Apps that need long-path
 * support fall back to Tier 0.
 *
 * Field meanings match the public extension; see
 * `docs/specs/extensions/XR_DXR_workspace_file_dialog.md`.
 *
 * @ingroup ipc
 */
#define IPC_FILE_PICKER_PATH_MAX     256   //!< Matches XR_MAX_FILE_PICKER_PATH_LENGTH_DXR. Sized so the encompassing IPC msg fits IPC_BUF_SIZE.
#define IPC_FILE_PICKER_TITLE_MAX    128   //!< Wire-format title size.
#define IPC_FILE_PICKER_FILTER_MAX   64    //!< Wire-format filter description / extensions size.
#define IPC_FILE_PICKER_FILTERS_MAX  4     //!< Wire-format filter rows.

struct ipc_file_picker_filter
{
	char description[IPC_FILE_PICKER_FILTER_MAX];
	char extensions[IPC_FILE_PICKER_FILTER_MAX];
};

struct ipc_file_picker_info
{
	uint32_t mode;                                            //!< XrFilePickerModeDXR cast to uint32_t
	uint32_t filter_count;
	uint64_t flags;                                           //!< XrFilePickerFlagsDXR
	char     title[IPC_FILE_PICKER_TITLE_MAX];
	char     default_path[IPC_FILE_PICKER_PATH_MAX];
	struct ipc_file_picker_filter filters[IPC_FILE_PICKER_FILTERS_MAX];
};

/*!
 * Wrapper struct so the proto generator (which only marshals named
 * struct types) can carry the picked path as a single argument to
 * `workspace_file_dialog_result`.
 *
 * @ingroup ipc
 */
struct ipc_file_picker_result_path
{
	char path[IPC_FILE_PICKER_PATH_MAX];
};

/*!
 * Display dashboard phase 8: the workspace controller a DIAG client asks the
 * service to launch (`system_workspace_launch`) — the registry subkey name
 * under `HKLM\Software\DisplayXR\WorkspaceControllers`, NUL-terminated.
 *
 * @ingroup ipc
 */
struct ipc_workspace_controller_id
{
	char id[64];
};

/*!
 * `system_workspace_launch` outcome (the `status` out-arg). The RPC itself
 * returns XRT_SUCCESS whenever it was understood; these say what happened.
 *
 * @ingroup ipc
 */
enum ipc_workspace_launch_status
{
	IPC_WORKSPACE_LAUNCH_STARTED = 0,         //!< spawn posted (same path as the hotkey)
	IPC_WORKSPACE_LAUNCH_NOT_ACTIVE = 1,      //!< id is not the controller the service spawns
	IPC_WORKSPACE_LAUNCH_DISABLED = 2,        //!< the controller's mode is "disabled"
	IPC_WORKSPACE_LAUNCH_ALREADY_RUNNING = 3, //!< it (or another instance) is already up
	IPC_WORKSPACE_LAUNCH_NO_CONTROLLER = 4,   //!< no controller registered / detected
	IPC_WORKSPACE_LAUNCH_UNSUPPORTED = 5,     //!< this service has no orchestrator
};

/*!
 * Phase 2.D: workspace input event wire format. Tagged union with
 * event_type as the discriminator. Mirrors the public XrWorkspaceInputEventDXR
 * but uses plain C types (no XR enum dependency in IPC headers). The state
 * tracker translates between this wire form and the public form so the
 * extension surface stays decoupled from IPC.
 *
 * Cursor coordinates are int64_t over the wire because the proto generator
 * does not support int32_t (see ipcproto/common.py); the public surface
 * uses int32_t and the state tracker truncates at the boundary.
 *
 * Sized to fit IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX events in IPC_BUF_SIZE.
 *
 * @ingroup ipc
 */
#define IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX 16

enum ipc_workspace_input_event_type
{
	IPC_WORKSPACE_INPUT_EVENT_POINTER        = 0,
	IPC_WORKSPACE_INPUT_EVENT_POINTER_HOVER  = 1,
	IPC_WORKSPACE_INPUT_EVENT_KEY            = 2,
	IPC_WORKSPACE_INPUT_EVENT_SCROLL         = 3,
	IPC_WORKSPACE_INPUT_EVENT_POINTER_MOTION = 4, //!< spec_version 6
	IPC_WORKSPACE_INPUT_EVENT_FRAME_TICK     = 5, //!< spec_version 6
	IPC_WORKSPACE_INPUT_EVENT_FOCUS_CHANGED  = 6, //!< spec_version 6
	IPC_WORKSPACE_INPUT_EVENT_WINDOW_POSE_CHANGED = 7, //!< spec_version 8: runtime-driven pose/size change
	IPC_WORKSPACE_INPUT_EVENT_MODAL_OPEN          = 8, //!< spec_version 10: client opened a Win32 modal popup
	IPC_WORKSPACE_INPUT_EVENT_MODAL_CLOSE         = 9, //!< spec_version 10: client's Win32 modal popup closed
	IPC_WORKSPACE_INPUT_EVENT_FILE_PICKER_REQUEST = 10, //!< spec_version 11: client called xrRequestFilePickerDXR
	IPC_WORKSPACE_INPUT_EVENT_FULLSCREEN_TOGGLED  = 11, //!< spec_version 15: client's fullscreen/maximize state transitioned
	IPC_WORKSPACE_INPUT_EVENT_CLIENT_CONNECTED    = 12, //!< spec_version 16: client connected (slot bound); controller owns per-client setup
	IPC_WORKSPACE_INPUT_EVENT_SCREENS_CHANGED     = 13, //!< spec_version 25: the workspace screen set changed (ADR-052)
};

struct ipc_workspace_input_event
{
	uint32_t event_type;       //!< enum ipc_workspace_input_event_type
	uint32_t timestamp_ms;     //!< Host monotonic ms, low 32 bits.
	union
	{
		struct
		{
			uint32_t hit_client_id;
			uint32_t hit_region;     //!< XrWorkspaceHitRegionDXR cast to uint32_t
			float    local_u;
			float    local_v;
			int64_t  cursor_x;
			int64_t  cursor_y;
			uint32_t button;         //!< 1=L, 2=R, 3=M
			uint32_t is_down;        //!< XrBool32 semantics
			uint32_t modifiers;      //!< bit0=SHIFT, bit1=CTRL, bit2=ALT
			uint32_t chrome_region_id; //!< spec_version 7: controller-defined region within chrome quad
		} pointer;
		struct
		{
			uint32_t prev_client_id;
			uint32_t prev_region;
			uint32_t curr_client_id;
			uint32_t curr_region;
			// spec_version 9: chromeRegionId the cursor is over (controller-
			// defined sub-region within a chrome quad). 0 = no chrome region
			// matched. Runtime fires POINTER_HOVER on EITHER slot OR
			// chromeRegionId transitions.
			uint32_t prev_chrome_region_id;
			uint32_t curr_chrome_region_id;
		} pointer_hover;
		struct
		{
			uint32_t vk_code;
			uint32_t is_down;
			uint32_t modifiers;
		} key;
		struct
		{
			float    delta_y;        //!< Wheel ticks; positive = scroll up
			int64_t  cursor_x;
			int64_t  cursor_y;
			uint32_t modifiers;
			//! XR_DXR_workspace_client_input: cursor in the target app's content
			//! rect, normalized (top-left origin). Written by the shared-surface
			//! router on a content app's copy only (NaN = no placed rect); the
			//! controller's copy leaves them 0. Same meaning as pointer.local_u/v
			//! and pointer_motion.local_u/v on an app's copy.
			float    local_u;
			float    local_v;
		} scroll;
		struct                      //!< spec_version 6: per-frame motion (capture-gated)
		{
			uint32_t hit_client_id;
			uint32_t hit_region;
			float    local_u;
			float    local_v;
			int64_t  cursor_x;
			int64_t  cursor_y;
			uint32_t button_mask;    //!< bit0=L, bit1=R, bit2=M (currently held)
			uint32_t modifiers;
			uint32_t chrome_region_id; //!< spec_version 7: controller-defined region within chrome quad
			uint32_t _pad;
		} pointer_motion;
		struct                      //!< spec_version 6: vsync-aligned frame tick
		{
			uint64_t timestamp_ns;
			float    viewer_x;     //!< spec_version 20: viewer eye-midpoint, display space (m)
			float    viewer_y;
			float    viewer_z;
			uint32_t viewer_valid; //!< 1 if viewer_* is populated, 0 otherwise
			int32_t  cursor_x;     //!< spec_version 22: OS cursor pos, workspace-window client px (top-left)
			int32_t  cursor_y;
		} frame_tick;
		struct                      //!< spec_version 6: focused-client transition
		{
			uint32_t prev_client_id;
			uint32_t curr_client_id;
		} focus_changed;
		struct                      //!< spec_version 8: runtime-driven pose/size change
		{
			uint32_t client_id;
			float    pose_orient_x;
			float    pose_orient_y;
			float    pose_orient_z;
			float    pose_orient_w;
			float    pose_pos_x;
			float    pose_pos_y;
			float    pose_pos_z;
			float    width_m;
			float    height_m;
		} window_pose_changed;
		struct                      //!< spec_version 10: Win32 modal popup state
		{
			uint32_t client_id;
		} modal;
		struct                      //!< spec_version 11: spatial file-picker request
		{
			// Payload is intentionally minimal so the event batch stays
			// under IPC_BUF_SIZE. The controller fetches the full
			// XrFilePickerInfoDXR-equivalent via
			// `workspace_get_file_picker_request(request_id)`.
			uint32_t client_id;
			uint32_t _pad;
			uint64_t request_id;
		} file_picker_request;
		struct                      //!< spec_version 15: fullscreen/maximize state transition
		{
			uint32_t client_id;
			uint32_t is_fullscreen;     //!< XrBool32 semantics (1 = entered, 0 = restored)
		} fullscreen_toggled;
		struct                      //!< spec_version 16: client connected (slot bound)
		{
			uint32_t client_id;
		} client_connected;
		struct                      //!< spec_version 25: the workspace screen set changed (ADR-052)
		{
			uint32_t generation;   //!< The set's new generation (as `workspace_enumerate_screens` reports).
			uint32_t screen_count; //!< Screens in the new set.
		} screens_changed;
	} u;
};

struct ipc_workspace_input_event_batch
{
	uint32_t count;
	struct ipc_workspace_input_event events[IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX];
};

// The batch rides in one reply (plus its xrt_result_t): a payload field must
// never grow the union past what fits.
static_assert(sizeof(struct ipc_workspace_input_event_batch) + 16 <= IPC_BUF_SIZE,
              "ipc_workspace_input_event_batch no longer fits one IPC reply");

/*!
 * Phase 8: 3D capture MVP. Bitmask of which views (sub-images) the workspace controller
 * is requesting from the service compositor's combined atlas.
 *
 * @ingroup ipc
 */
#define IPC_CAPTURE_FLAG_ATLAS (1u << 0)
// Stage selector (W6 of #396): capture the projection-only atlas (no window-space
// / chrome) instead of the post-compose ATLAS. The service-side projection-only
// readback lands in a follow-up (Phase 2b); until then the service writes nothing
// for this bit and the caller sees it absent from views_written.
#define IPC_CAPTURE_FLAG_PROJECTION_ONLY (1u << 1)
// #1810: request-only MODIFIER, never a stage and never reported back in
// views_written. Asks the service to write the atlas's TRUE alpha instead of
// forcing it opaque — the client's DXR_ATLAS_CAPTURE_RAW_ALPHA, carried over the
// wire because the service reads its OWN environment, not the client's. A service
// that predates the bit ignores it (it only tests the two stage bits), so an old
// service + new client degrades to "service env decides", exactly as before.
#define IPC_CAPTURE_FLAG_RAW_ALPHA (1u << 2)
#define IPC_CAPTURE_FLAG_ALL (IPC_CAPTURE_FLAG_ATLAS)

#define IPC_CAPTURE_PATH_MAX 256

/*!
 * Phase 8: request struct for workspace_capture_frame. Wraps the path prefix
 * (without extension — runtime appends "_atlas.png") because the IPC
 * schema only supports struct/scalar parameter types.
 *
 * @ingroup ipc
 */
struct ipc_capture_request
{
	char path_prefix[IPC_CAPTURE_PATH_MAX];
	uint32_t flags; // IPC_CAPTURE_FLAG_* bitmask
};

/*!
 * Phase 8: result returned by workspace_capture_frame. The runtime fills this
 * with the metadata needed for a sidecar JSON file (timestamp, atlas/eye
 * dimensions, stereo layout, display physical size, eye poses at capture).
 *
 * @ingroup ipc
 */
struct ipc_capture_result
{
	uint64_t timestamp_ns;
	uint32_t atlas_width;
	uint32_t atlas_height;
	uint32_t eye_width;
	uint32_t eye_height;
	uint32_t views_written; // bitmask of IPC_CAPTURE_FLAG_* actually written
	uint32_t tile_columns;
	uint32_t tile_rows;
	float display_width_m;
	float display_height_m;
	float eye_left_m[3];
	float eye_right_m[3];
	char _pad[16];
};

/*!
 * Phase 2.C: maximum chrome hit regions per layout. Mirrors
 * XR_WORKSPACE_CHROME_MAX_HIT_REGIONS_DXR — kept fixed-size so the wire form
 * stays POD.
 *
 * @ingroup ipc
 */
#define IPC_WORKSPACE_CHROME_MAX_HIT_REGIONS 8

/*!
 * Phase 2.C: one controller-defined hit region inside a chrome quad. POD
 * mirror of XrWorkspaceChromeHitRegionDXR.
 *
 * @ingroup ipc
 */
struct ipc_workspace_chrome_hit_region
{
	uint32_t id;            //!< Controller-defined; 0 = no region
	float    bounds_x;       //!< Top-left U in [0,1]
	float    bounds_y;       //!< Top-left V in [0,1]
	float    bounds_w;       //!< Extent U in [0,1]
	float    bounds_h;       //!< Extent V in [0,1]
};

/*!
 * Phase 2.C: layout for a controller-submitted chrome quad. POD mirror of
 * XrWorkspaceChromeLayoutDXR, with the variable-length region array inlined
 * as a fixed-size array so the wire stays POD.
 *
 * @ingroup ipc
 */
struct ipc_workspace_chrome_layout
{
	struct xrt_pose pose_in_client;   //!< Chrome quad pose in client-window-local space
	float    size_w_m;                //!< Chrome quad width in meters
	float    size_h_m;                //!< Chrome quad height in meters
	uint32_t follows_window_orient;   //!< XrBool32; if true chrome rotates with window
	float    depth_bias_meters;       //!< Bias toward eye; 0 = runtime default (0.001)
	uint32_t hit_region_count;        //!< <= IPC_WORKSPACE_CHROME_MAX_HIT_REGIONS
	struct ipc_workspace_chrome_hit_region hit_regions[IPC_WORKSPACE_CHROME_MAX_HIT_REGIONS];
	uint32_t anchor_to_window_top_edge; //!< spec_version 8: pose.y = offset above window top
	float    width_as_fraction_of_window; //!< spec_version 8: 0 = absolute, > 0 = win_w * frac
};

/*!
 * spec_version 24: maximum controller-reserved key chords per registration.
 * Mirrors XR_WORKSPACE_MAX_RESERVED_KEYS_DXR — kept fixed-size so the wire
 * form stays POD.
 *
 * @ingroup ipc
 */
#define IPC_WORKSPACE_MAX_RESERVED_KEYS 32

/*!
 * spec_version 24: the controller's reserved-key table. POD mirror of the
 * XrWorkspaceReservedKeyDXR[] passed to xrSetWorkspaceReservedKeysDXR, inlined
 * as a fixed-size array so the wire stays POD. count == 0 restores the
 * runtime's built-in default reserved set.
 *
 * @ingroup ipc
 */
struct ipc_workspace_reserved_key
{
	uint32_t vk_code;   //!< Win32 VK_*
	uint32_t modifiers; //!< bit0=SHIFT, bit1=CTRL, bit2=ALT
};

struct ipc_workspace_reserved_keys
{
	uint32_t count;     //!< <= IPC_WORKSPACE_MAX_RESERVED_KEYS
	struct ipc_workspace_reserved_key keys[IPC_WORKSPACE_MAX_RESERVED_KEYS];
};

/*!
 * spec_version 13: session-global cursor source. The controller renders
 * its cursor sprite into a swapchain (allocated via
 * xrCreateWorkspaceCursorSwapchainDXR) and points the runtime at it via
 * xrSetWorkspaceCursorDXR. The runtime samples that swapchain's latest
 * released image in its per-frame cursor render pass.
 *
 * @ingroup ipc
 */
struct ipc_workspace_cursor_info
{
	uint32_t swapchain_id;    //!< IPC swapchain id, or UINT32_MAX = hide
	float    hot_x;           //!< Sprite UV X [0,1] of the click point
	float    hot_y;           //!< Sprite UV Y [0,1]
	float    size_meters;     //!< Physical size (width = height)
	uint32_t visible;         //!< XrBool32; 0 = hidden even if swapchain valid
};

/*!
 * XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4): one frame's runtime-drawn
 * cursor request, as the state tracker built it (`u_cursor_draw_request`), sent
 * by `compositor_set_cursor_draw_request` right before the `layer_commit` it
 * belongs to. POD mirror; only sent on a frame that armed the request (§0: no
 * request, no IPC traffic, no service state).
 *
 * The app's own sprite swapchain does not cross yet (the default look only);
 * the client refuses that case itself (`willDraw` = false).
 *
 * @ingroup ipc
 */
struct ipc_cursor_draw_request
{
	uint32_t view_count; //!< views below, view i is drawn into atlas tile i
	//! Per view: origin.xy, axis_x.xy, axis_y.xy (`u_cursor_draw_view`,
	//! tile-normalised, origin top-left, y down).
	float view[XRT_MAX_VIEWS][6];
	float hot_u, hot_v; //!< the app sprite's hotspot (unused for the default look)
	float size_m;       //!< sprite height on the panel, metres; <= 0 = the OS cursor's size
	float disparity;    //!< the placement's FILTERED disparity (eye baselines; B.7 softening)
	uint32_t report_only; //!< #1952 probe: run every check, report, draw nothing
	uint32_t zone_valid;  //!< #1949 zone request (the service refuses these for now)
	uint32_t zone_id;
	int32_t zone_rect[4]; //!< x, y, w, h as submitted
};

/*!
 * The service's answer to the PREVIOUS `compositor_set_cursor_draw_request` of
 * this client (#1952 across the process boundary): the outcome of a request is
 * only known when the frame it rode is drawn, so it comes back with the next
 * request - one frame later than in-process. `answered` = 0 until the service
 * has seen a request at all.
 *
 * @ingroup ipc
 */
struct ipc_cursor_draw_outcome
{
	uint32_t answered; //!< 0 = nothing to report yet
	uint32_t drew;     //!< 1 = drawn (or, report-only, would have been)
	uint32_t reason;   //!< enum u_cursor_draw_refusal when !drew
	uint32_t _pad;
};

/*!
 * XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6): what the
 * client asks the D3D11 service to measure at its next commit - the
 * `u_cursor_measure_request` of the frame, field for field.
 *
 * @ingroup ipc
 */
struct ipc_cursor_measure_request
{
	uint64_t tag;              //!< echoed in the result so the client can age it
	float u, v;                //!< cursor hotspot, canvas-normalised (origin top-left)
	float height;              //!< sprite height, canvas heights (sizes the footprint)
	uint32_t view_index[2];    //!< projection-layer views: the outermost active pair, [0] left
	uint32_t _pad;
};

/*!
 * The service's newest finished measurement for this client (one to three
 * frames old: the copy is read back without waiting) - the
 * `u_cursor_measure_result` field for field. `valid` = 0 until one has come back.
 *
 * @ingroup ipc
 */
struct ipc_cursor_measure_result
{
	uint64_t tag;
	uint32_t valid;
	uint32_t confident;    //!< 0 = no confident content (the screen plane)
	float disparity_px;    //!< x_B - x_A, sub-image px: < 0 = crossed (in front)
	float sub_w;           //!< the sub-image width it was measured in
	float ncc;             //!< diagnostics below
	uint32_t matched;
	uint32_t lr_rejected;
	uint32_t reused;
};

/*!
 * spec_version 17: session-global overlay source. The controller renders a
 * display-spanning UI (e.g. taskbar) into a swapchain (allocated via
 * xrCreateWorkspaceOverlaySwapchainDXR) and docks it via xrSetWorkspaceOverlayDXR.
 * The runtime composites that swapchain's latest released image at z = 0 (zero
 * disparity) at the controller's anchor/pivot — no raycast, no per-eye disparity.
 *
 * @ingroup ipc
 */
struct ipc_workspace_overlay_info
{
	uint32_t swapchain_id;    //!< IPC swapchain id, or UINT32_MAX = hide
	float    anchor_x;        //!< Normalized display position X [0,1] of dock point
	float    anchor_y;        //!< Normalized display position Y [0,1] of dock point
	float    pivot_x;         //!< Normalized sprite UV X [0,1] mapped onto anchor
	float    pivot_y;         //!< Normalized sprite UV Y [0,1] mapped onto anchor
	float    size_w_m;        //!< Physical overlay width in meters
	float    size_h_m;        //!< Physical overlay height in meters
	uint32_t visible;         //!< XrBool32; 0 = hidden even if swapchain valid
	uint32_t stereo_sbs;      //!< spec_version 19: XrBool32; 1 = side-by-side stereo overlay
	uint32_t overlay_id;      //!< spec_version 21: keyed-map slot; 0 = default slot. !visible or hidden swapchain removes this id.
};

/*!
 * spec_version 25 (ADR-052): the workspace's screens, as
 * `workspace_enumerate_screens` returns them. POD mirror of
 * XrWorkspaceScreenDXR; flags are the `XR_WORKSPACE_SCREEN_*_BIT_DXR` bits.
 * Sized so the reply stays inside IPC_BUF_SIZE.
 *
 * @ingroup ipc
 */
#define IPC_WORKSPACE_MAX_SCREENS 8
#define IPC_WORKSPACE_SCREEN_PLUGIN_ID_MAX 48

struct ipc_workspace_screen
{
	uint64_t id;              //!< Registry monitor id (= XR_DXR_display_info displayId).
	int32_t desktop_x;        //!< Desktop rect, OS virtual-desktop pixels.
	int32_t desktop_y;
	uint32_t desktop_w;
	uint32_t desktop_h;
	float width_m;            //!< Physical size of the visible area, metres.
	float height_m;
	uint32_t flags;           //!< XR_WORKSPACE_SCREEN_*_BIT_DXR.
	uint32_t mode_index;      //!< Presenter's rendering-mode index (presenters only).
	uint32_t view_count;      //!< That mode's view count (0 = unknown).
	uint32_t hardware_3d;     //!< XrBool32: the presenter's panel is in hardware 3D.
	float nominal_viewer_m[3]; //!< Nominal viewer relative to the screen centre, metres.
	char plugin_id[IPC_WORKSPACE_SCREEN_PLUGIN_ID_MAX]; //!< Claiming plug-in ("" = none).
};

struct ipc_workspace_screen_list
{
	uint32_t count;           //!< <= IPC_WORKSPACE_MAX_SCREENS
	uint32_t generation;      //!< Bumped on every change a controller must react to.
	struct ipc_workspace_screen screens[IPC_WORKSPACE_MAX_SCREENS];
};

/*!
 * spec_version 25 (ADR-052): a window placement in one screen's display space
 * — the wire form of XrWorkspaceWindowPlacementDXR. screen_id 0 = the primary.
 *
 * @ingroup ipc
 */
struct ipc_workspace_window_placement
{
	uint64_t screen_id;
	struct xrt_pose pose;
	float width_m;
	float height_m;
};

/*!
 * Phase 2.C spec_version 9: per-client visual style applied at workspace
 * content blit time. POD mirror of XrWorkspaceClientStyleDXR — the wire
 * form for xrSetWorkspaceClientStyleDXR.
 *
 * @ingroup ipc
 */
struct ipc_workspace_client_style
{
	float corner_radius;            //!< Fraction of window height; 0 = sharp
	float edge_feather_meters;      //!< Soft alpha falloff width in meters; 0 = crisp
	float focus_glow_color[4];      //!< RGBA, applied only when client is focused
	float focus_glow_intensity;     //!< Multiplier on color.a; 0 disables
	float focus_glow_falloff_meters;//!< Halo extent in meters from rounded perimeter
};

/*!
 * State for a connected application.
 *
 * @ingroup ipc
 */
struct ipc_app_state
{
	// Stable and unique ID of the client, only unique within this instance.
	uint32_t id;

	bool primary_application;
	bool session_active;
	bool session_visible;
	bool session_focused;
	bool session_overlay;
	bool io_active;
	uint32_t z_order;
	pid_t pid;
	struct xrt_application_info info;
	//! #960: the VERIFIED class (enum xrt_client_class); info.declared_client_class is the claim.
	uint32_t client_class;
};

/*!
 * Session-less runtime status snapshot for diagnostics (#558). Served from
 * system-level state so a monitor client without a session (e.g. the Android
 * diag dashboard) can read it.
 *
 * @ingroup ipc
 */
struct ipc_display_status
{
	bool mode_valid;                //!< Head device present; active mode below is meaningful.
	uint32_t active_rendering_mode; //!< head->hmd->active_rendering_mode_index.
	bool tracking_valid;            //!< A display processor answered the eye-position query.
	bool is_tracking;               //!< Live eye-tracking lock (meaningful iff tracking_valid).
};


/*!
 * Arguments for creating swapchains from native images.
 */
struct ipc_arg_swapchain_from_native
{
	uint32_t sizes[XRT_MAX_SWAPCHAIN_IMAGES];
};

/*!
 * Max rects one weave_submit batch carries (spec v3). Mirrors
 * XR_WEAVE_SUBMIT_MAX_RECTS_DXR; sized so the encompassing IPC message stays
 * well within IPC_BUF_SIZE (16 B/rect -> 512 B of rects).
 */
#define IPC_WEAVE_SUBMIT_RECTS_MAX 32

/*!
 * Max FLAT rects one weave_submit carries (spec v8, browser#88). Mirrors
 * XR_WEAVE_SUBMIT_MAX_FLAT_RECTS_DXR. Deliberately half the weave-rect bound:
 * this list describes panel furniture (bands, gutters, chrome), not per-element
 * geometry, and it has to share the same fixed IPC message — see the size
 * accounting on @ref ipc_arg_weave_submit.
 */
#define IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX 16

/*!
 * Max rects one weave_set_screen_flat_regions call latches (spec v8). Mirrors
 * XR_WEAVE_SET_MAX_SCREEN_FLAT_RECTS_DXR.
 */
#define IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX 8

/*!
 * One window-relative weave sub-rect on the wire (bound-window client pixels,
 * y-down).
 *
 * @ingroup ipc
 */
struct ipc_weave_rect
{
	int32_t x;  //!< Sub-rect left
	int32_t y;  //!< Sub-rect top
	uint32_t w; //!< Sub-rect width in pixels
	uint32_t h; //!< Sub-rect height in pixels
};

/*!
 * XR_DXR_weave over IPC (#625): per-frame weave_submit arguments. The pre-weave
 * input texture rides as an in_handle (xrt_graphics_buffer_handle_t); this POD
 * carries the window-relative output sub-rect(s). The interlace is DP-internal
 * (reads the vendor's own eye tracker), so nothing eye-related travels in;
 * weave_submit RETURNS the tracked eyes (struct xrt_eye_positions) for the
 * caller's off-axis rendering.
 *
 * rect_count discriminates the two input-layout contracts (spec v3):
 * 0 = legacy single-rect — the input texture is an element-sized 2x1 SBS atlas
 * for rect_x/y/w/h (byte-equivalent to spec v2; rects[] unused). >= 1 = batch —
 * the input texture is window-sized with each rect's SBS content at that
 * rect's own window position; rect_x/y/w/h unused.
 *
 * @ingroup ipc
 */
struct ipc_arg_weave_submit
{
	int32_t rect_x;  //!< Legacy sub-rect left, bound-window client pixels (y-down)
	int32_t rect_y;  //!< Legacy sub-rect top, bound-window client pixels (y-down)
	uint32_t rect_w; //!< Legacy sub-rect width in pixels
	uint32_t rect_h; //!< Legacy sub-rect height in pixels
	uint32_t rect_count; //!< 0 = legacy layout (rect_x/y/w/h); 1..MAX = batch layout (rects[])
	struct ipc_weave_rect rects[IPC_WEAVE_SUBMIT_RECTS_MAX]; //!< Batch rects (first rect_count valid)

	//! XR_DXR_weave v4 (browser#18): DP-composited 2D overlay atlas. When
	//! @c have_overlay is non-zero a SECOND in_handle (index 1) rides the call:
	//! a window-sized premultiplied-alpha RGBA atlas the runtime composites OVER
	//! the woven output (final = woven*(1 - a) + overlay). The whole atlas is
	//! composited (premul alpha is authoritative), so per-overlay scope rects are
	//! NOT carried on the wire — the message must stay within IPC_BUF_SIZE (a
	//! second rects[] array would overflow it). @c overlay_rect_count is retained
	//! as a forward-compat hint count only; the rects themselves ride a future
	//! transport if scoping is ever needed.
	uint32_t have_overlay;       //!< 0 = no overlay (one in_handle); 1 = overlay atlas is handles[1]
	uint32_t overlay_rect_count; //!< forward-compat hint; rects not carried on the wire (whole-atlas composite)

	//! XR_DXR_weave v5 (browser#22): 1 = first submit of the frame — the runtime
	//! clears its window-sized woven output to premultiplied transparent (0,0,0,0)
	//! before weaving this submit's rects, so gaps between tiles are transparent
	//! (not stale) and the caller can draw the woven output back WHOLE-WINDOW.
	//! 0 (default) = legacy: no clear, later submits of a >MAX-rect frame accumulate.
	uint32_t weave_frame_first;

	//! XR_DXR_weave v6 (#774): N-view worst-case atlas layout. When @c view_count
	//! is non-zero the input texture is NOT per-rect squeezed SBS — it is a
	//! worst-case-sized N-view atlas with tiles packed contiguously from the
	//! top-left at (@c content_view_w, @c content_view_h), exactly like a native
	//! handle app's swapchain (ADR-010 / ADR-030). The runtime hands it to the DP
	//! as-is when it exactly fills the active mode's atlas, else crops the packed
	//! region first; the per-rect unpack blits are skipped entirely. @c rects then
	//! carry only a scope hint (zone mask / caller draw-back), not layout.
	//! view_count 0 = spec v3/v4/v5 behaviour, byte-for-byte unchanged.
	uint32_t view_count;      //!< 0 = legacy SBS layout; else active mode view count (== tile_columns * tile_rows)
	uint32_t tile_columns;    //!< Active mode atlas grid columns
	uint32_t tile_rows;       //!< Active mode atlas grid rows
	uint32_t content_view_w;  //!< Per-tile content width  = window width  * mode view_scale_x
	uint32_t content_view_h;  //!< Per-tile content height = window height * mode view_scale_y

	//! XR_DXR_weave v8 (browser#88): regions of THIS submit that must be
	//! physically FLAT. The runtime publishes the per-region hardware wish as
	//! union(@c rects) minus union(@c flat_rects) — see XrWeaveSubmitFlatRegionsDXR.
	//! ADVISORY and hardware-only: it moves the panel's 3D element, never content,
	//! so flat_rect_count 0 is byte-for-byte the pre-v8 behaviour.
	//!
	//! APPENDED AT THE END on purpose. This struct is a fixed-size POD in a fixed
	//! IPC_BUF_SIZE (1024 B) message, so growth is size-accounted: 564 B before v8
	//! + 4 (flat_rect_count) + 256 (16 * 16 B) = 824 B, plus the 4 B command word
	//! = 828 of 1024. There is no version negotiation on this wire and none is
	//! needed — the client DLL and the service are gated to the same u_git_tag at
	//! xrCreateInstance, so a mismatched pair never connects in the first place.
	uint32_t flat_rect_count; //!< 0..IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX (0 = no flat regions)
	struct ipc_weave_rect flat_rects[IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX]; //!< first flat_rect_count valid

	//! XR_DXR_weave v13 (XrWeaveSubmitMonoIn2DDXR): 1 = while this session's
	//! hardware state is 2D, present one view flat instead of the weave
	//! (desktop-Linux engine; ignored elsewhere). Appended, same accounting as
	//! v8: 824 + 4 = 828 B; the dma-buf call is 4 + 828 + 136 = 968 of 1024.
	uint32_t mono_in_2d;

	//! XR_DXR_weave v14 (XrWeaveSubmitOverlayUnchangedDXR): 1 = this submit's
	//! overlay atlas holds exactly the previous accepted submit's pixels, so the
	//! DP may reuse derived work (its lens prefilter of the 2D layer, ADR-027
	//! Amendment). Advisory; 0 = may have changed (pre-v14 behaviour). Appended:
	//! 828 + 4 = 832 B; the dma-buf call is 4 + 832 + 136 = 972 of 1024.
	uint32_t overlay_unchanged;

	//! XR_DXR_weave v15 (XrWeaveSubmitOverlayFilterDXR): the caller's lens-filter
	//! strength for the overlay, [0,1]; NEGATIVE = not set (the DP's own default).
	//! Appended: 832 + 4 = 836 B; the dma-buf call is 4 + 836 + 136 = 976 of 1024.
	float overlay_filter_strength;

	//! XR_DXR_weave v24 (XrWeaveSubmitInputFenceDXR): > 0 = the input has no keyed
	//! mutex and is ready once the session's input fence reaches this value; 0 =
	//! the keyed-mutex contract. Appended: 4 B padding + 8 = 848 B; the dma-buf
	//! call stays within IPC_BUF_SIZE (static_assert in ipc_server_handler.c).
	uint64_t input_fence_value;
};

/*!
 * XR_DXR_weave v8 (browser#88): STICKY screen-space flat regions
 * (xrWeaveSetScreenFlatRegionsDXR). Unlike @ref ipc_arg_weave_submit's per-submit
 * list these are ABSOLUTE PHYSICAL SCREEN pixels and are LATCHED at the service
 * until the next call — screen-anchored furniture (a browser's toolbar / tab
 * strip) that must stay flat regardless of what any individual frame submits.
 * A call REPLACES the latch wholesale; @c rect_count 0 clears it.
 *
 * @ingroup ipc
 */
struct ipc_arg_weave_screen_flat_regions
{
	uint32_t rect_count; //!< 0..IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX (0 = clear the latch)
	struct ipc_weave_rect rects[IPC_WEAVE_SET_SCREEN_FLAT_RECTS_MAX]; //!< absolute screen px (y-down)
};

/*!
 * Max memory planes one dma-buf carries on the weave wire (spec v10, #1699).
 * Mirrors XR_WEAVE_DMABUF_MAX_PLANES_DXR and XRT_WEAVE_DMABUF_MAX_PLANES.
 */
#define IPC_WEAVE_DMABUF_MAX_PLANES 4

/*!
 * One dma-buf's layout on the weave wire (spec v10, desktop Linux, #1699): the
 * POD half of @ref xrt_weave_dmabuf_desc. The fd itself never rides in a POD —
 * it crosses as an in_handle (SCM_RIGHTS), and this names what it is. 64 bytes.
 *
 * @ingroup ipc
 */
struct ipc_weave_dmabuf
{
	uint64_t drm_modifier; //!< DRM format modifier, verbatim (never DRM_FORMAT_MOD_INVALID)
	uint64_t buffer_id;    //!< caller-chosen stable buffer identity (import-cache key); 0 = none
	uint32_t width;
	uint32_t height;
	uint32_t drm_fourcc;
	uint32_t plane_count; //!< 1..IPC_WEAVE_DMABUF_MAX_PLANES
	uint32_t offsets[IPC_WEAVE_DMABUF_MAX_PLANES];
	uint32_t strides[IPC_WEAVE_DMABUF_MAX_PLANES];
};

/*!
 * XR_DXR_weave v10 (#1699): the dma-buf half of a weave_submit_dmabuf call. The
 * other half is the unchanged @ref ipc_arg_weave_submit, so rects / overlay
 * presence / layout / flat regions mean exactly what they mean on weave_submit.
 *
 * In-handle slots (all fds on desktop Linux, where xrt_graphics_buffer_handle_t
 * and xrt_graphics_sync_handle_t are both `int`, so a sync_file may ride the
 * buffer-typed in_handles array — a documented pun, not an accident):
 *  - [0] the input dma-buf (always);
 *  - [1] the overlay dma-buf, iff ipc_arg_weave_submit::have_overlay;
 *  - [acquire_fence_slot] the acquire sync_file, iff acquire_fence_slot != 0.
 *    Slot 0 is always the input, so 0 doubles as "no fence" and a zeroed struct
 *    is the fence-less submit.
 *
 * The reply's single out handle (named release_fences in proto.json) is the
 * per-frame release sync_file, or none when the weave completed synchronously.
 *
 * Why a separate call rather than growing weave_submit: weave_submit is the
 * shipping hot path on Windows / macOS / Android. Adding out_handles to it would
 * add a second (empty) pipe message to every Windows submit, and 136 dead bytes
 * to every non-Linux message. This call carries both only where they mean
 * something. Size: 4 (cmd) + 824 (ipc_arg_weave_submit) + 136 (this) + 4
 * (handle_count) = 968 of IPC_BUF_SIZE 1024, asserted in ipc_server_handler.c.
 *
 * @ingroup ipc
 */
struct ipc_arg_weave_dmabuf
{
	struct ipc_weave_dmabuf input;   //!< describes in_handles[0]
	struct ipc_weave_dmabuf overlay; //!< describes in_handles[1] when have_overlay; else zero
	uint32_t acquire_fence_slot;     //!< in_handles index of the acquire sync_file; 0 = none
	uint32_t _reserved;              //!< zero; keeps the struct 8-byte sized
};

/*!
 * XR_DXR_weave v10 (#1699): the woven output's layout, replied by
 * weave_get_output_dmabuf beside the fd (which rides as the out handle). The
 * POD half of @ref xrt_weave_dmabuf_output_desc. 64 bytes.
 *
 * @ingroup ipc
 */
struct ipc_weave_dmabuf_output
{
	uint64_t drm_modifier;
	uint64_t size; //!< total allocation size in bytes
	uint32_t width;
	uint32_t height;
	uint32_t drm_fourcc;
	uint32_t plane_count;
	uint32_t offsets[IPC_WEAVE_DMABUF_MAX_PLANES];
	uint32_t strides[IPC_WEAVE_DMABUF_MAX_PLANES];
};

/*
 *
 * XR_DXR_lift (ADR-042) — 2D→3D conversion streams over IPC.
 *
 * Streams are owned by the IPC CLIENT (not a session): a stream created on a
 * connection dies with it. The lift calls need no compositor session, so a
 * headless probe (`displayxr-cli lift`) can drive them on a raw connection.
 *
 */

//! Max explicit viewpoints on the wire. Mirrors XR_LIFT_MAX_VIEWS_DXR.
#define IPC_LIFT_MAX_VIEWS 8
//! Max lifted weave rects per submit. Mirrors XR_WEAVE_SUBMIT_MAX_LIFT_RECTS_DXR.
#define IPC_LIFT_WEAVE_RECTS_MAX 8
//! Largest blob the service will send in one lift_acquire_blob reply.
#define IPC_LIFT_BLOB_MAX_BYTES (256u * 1024u * 1024u)
//! XR_DXR_lift spec 6: largest camera-block / facts JSON a blob acquire carries (each).
#define IPC_LIFT_BLOB_JSON_MAX_BYTES (64u * 1024u)

/*!
 * The conversion module's capabilities (xrGetLiftPropertiesDXR). Field values
 * are the DP-side encoding (xrt_dp_lift.h), which XR_DXR_lift mirrors.
 *
 * @ingroup ipc
 */
struct ipc_lift_properties
{
	uint32_t modes;
	uint32_t max_streams;
	uint32_t max_views;
	uint32_t depth_semantics;
	uint32_t state;
	uint32_t aux_outputs; //!< XRT_DP_LIFT_AUX_* (XR_DXR_lift v3)
	uint64_t typical_latency_ns;
	char backend[32];
	uint32_t aux_depth_semantics; //!< XRT_DP_LIFT_DEPTH_* of the aux depth
	uint32_t reserved;
	//! XRT_DP_LIFT_HAS_MODULE_INFO: which module, and why it is (not) usable.
	uint32_t module_status;
	uint32_t reserved2;
	char module_version[48];
	char module_detail[96];
};

/*!
 * Per-frame conversion parameters on the wire (XrLiftOptionsDXR).
 *
 * @ingroup ipc
 */
struct ipc_lift_params
{
	float convergence;         //!< < 0 = auto
	float strength;
	uint32_t inpaint;
	uint32_t view_count;       //!< 0 = module default
	uint32_t viewpoint_count;  //!< 0 = tracked eyes; else explicit, <= IPC_LIFT_MAX_VIEWS
	float focal_px;            //!< input focal length, input pixels; <= 0 = unknown
	float viewpoints[3 * IPC_LIFT_MAX_VIEWS]; //!< xyz, display space, metres
	uint32_t has_view_control;                //!< XrLiftViewControlDXR chained (ADR-048)
	struct xrt_lift_view_control view_control;
	struct xrt_lift_rig rig; //!< XR_DXR_lift v3 app rig; type NONE = none
};

/*!
 * lift_submit_frame arguments. The input texture rides as in_handle[0] (a
 * D3D11 shared handle; legacy DXGI handles low-bit tagged, as weave_submit).
 *
 * @ingroup ipc
 */
struct ipc_arg_lift_submit
{
	uint64_t stream_id;
	int64_t source_time; //!< caller's timestamp, echoed on the result
	uint32_t width;      //!< region of the input to convert, from (0,0)
	uint32_t height;
	uint32_t has_params; //!< 0 = the stream's last / default parameters
	uint32_t reserved;
	struct ipc_lift_params params;
};

/*!
 * One finished texture result (xrAcquireLiftResultDXR). The shared texture and
 * fence travel separately (lift_get_output / lift_get_fence), only when
 * @c output_realloc says the caller needs them (first acquire, size/format
 * change) — the weave output pattern.
 *
 * @ingroup ipc
 */
struct ipc_lift_result
{
	uint64_t frame_id;
	int64_t source_time;
	uint64_t fence_value;
	uint64_t latency_ns;
	uint32_t width;
	uint32_t height;
	uint32_t format;         //!< DXGI_FORMAT
	uint32_t view_count;
	uint32_t output_realloc; //!< 1 = the export texture changed since the last acquire
	uint32_t viewpoint_count; //!< ADR-048 echo; 0 = none
	float viewpoints[3 * IPC_LIFT_MAX_VIEWS];
	float rect_center[3];
	float rect_size[2];
	struct xrt_lift_depth_info depth; //!< XR_DXR_lift v3 auxiliary depth (handle via lift_get_depth_output)
};

/*!
 * One lift-flagged weave rect. EXPLICIT viewpoints (XR_DXR_lift v3) do NOT
 * ride here — 8 rects of them would overflow IPC_BUF_SIZE — but in one
 * lift_weave_rect_viewpoints call per such rect, sent just before
 * lift_weave_rects; @c viewpoint_count says whether this rect expects them.
 *
 * @ingroup ipc
 */
struct ipc_lift_weave_rect
{
	uint64_t stream_id;
	uint32_t rect_index; //!< index into the NEXT weave_submit's rects[]
	uint32_t has_params;
	float convergence;
	float strength;
	uint32_t inpaint;
	uint32_t view_count;
	float focal_px;
	uint32_t has_view_control; //!< XrLiftViewControlDXR chained (ADR-048)
	struct xrt_lift_view_control view_control;
	uint32_t viewpoint_count; //!< XR_DXR_lift v3: EXPLICIT viewpoints staged for it; 0 = tracked
	struct xrt_lift_rig rig;  //!< XR_DXR_lift v3 app rig; type NONE = none
	uint32_t depth_cursor;    //!< XR_DXR_cursor_depth v6: draw the depth cursor on this rect
	//! XrCursorDepthLiftRectDXR::flags (spec v9: bit 0 = both sides of the glass).
	//! Took the slot of the former reserved word: the layout is unchanged.
	uint32_t depth_cursor_flags;
};

/*!
 * lift_weave_rect_viewpoints arguments (XR_DXR_lift v3): the EXPLICIT
 * viewpoints of one lifted rect of the NEXT lift_weave_rects on the same
 * connection, keyed by stream (display space, metres). Consumed — and the
 * staging cleared — by that lift_weave_rects.
 *
 * @ingroup ipc
 */
struct ipc_arg_lift_rect_viewpoints
{
	uint64_t stream_id;
	uint32_t viewpoint_count; //!< <= IPC_LIFT_MAX_VIEWS
	uint32_t reserved;
	float viewpoints[3 * IPC_LIFT_MAX_VIEWS];
};

/*!
 * lift_weave_rects arguments: the lift-flagged rects of the weave_submit that
 * immediately follows on the same connection (count 0 = none; the service
 * consumes the set with that submit).
 *
 * @ingroup ipc
 */
struct ipc_arg_lift_weave_rects
{
	uint32_t count;
	uint32_t reserved;
	struct ipc_lift_weave_rect rects[IPC_LIFT_WEAVE_RECTS_MAX];
};

/*!
 * XR_DXR_weave v12 (browser-pvt#180): the origin this submit's woven output was
 * woven for, replied by weave_submit_dmabuf as its LAST out field (after the
 * v10 fields, whose offsets it leaves untouched). POD mirror of
 * @ref xrt_weave_woven_origin; explicit widths, no bool, 40 bytes.
 *
 * Per frame, so it rides the per-frame submit reply — not weave_get_output_dmabuf,
 * which a client calls only when the output is (re)allocated. The wire has no
 * version negotiation: a client DLL and a service that differ are refused at
 * connect by the u_git_tag gate (XRT_ERROR_IPC_VERSION_SKEW), so a v11 reply
 * size never meets a v12 reader.
 *
 * @ingroup ipc
 */
struct ipc_weave_woven_origin
{
	uint64_t serial; //!< monotonic per woven output; 0 = none
	int32_t x;       //!< device px, desktop-absolute (the bound geometry)
	int32_t y;
	int32_t logical_x; //!< the bind's logical origin, verbatim
	int32_t logical_y;
	float logical_scale;    //!< the bind's scale, verbatim
	uint32_t valid;         //!< 1 = x/y valid
	uint32_t logical_valid; //!< 1 = logical_x/y/scale valid
	uint32_t _reserved;     //!< zero; keeps the struct 8-byte sized
};

/*!
 * Arguments for xrt_device::get_view_poses with two views.
 */
struct ipc_info_get_view_poses_2
{
	struct xrt_fov fovs[XRT_MAX_VIEWS];
	struct xrt_pose poses[XRT_MAX_VIEWS];
	struct xrt_space_relation head_relation;
};

/*!
 * XR_DXR_view_rig over IPC (#396 W7): rig kinds on the wire.
 */
#define IPC_VIEW_RIG_NONE 0
#define IPC_VIEW_RIG_DISPLAY 1
#define IPC_VIEW_RIG_CAMERA 2

/*!
 * XR_DXR_view_rig spec 6: ipc_view_rig_info::follow_flags bits. The client
 * translates each XrViewRigFollowDXR::flags bit it knows into its wire bit
 * (oxr_session.c); the server never sees the OpenXR header.
 */
#define IPC_VIEW_RIG_FOLLOW_NAVIGATION_BIT ((uint64_t)0x1)

/*!
 * XR_DXR_view_rig over IPC (#396 W7): a chained rig descriptor crossing the
 * boundary (oxr client -> service) for ONE xrLocateViews call. POD mirror of
 * the client's already-clamped oxr_view_rig_state. Strictly per-locate —
 * never latched on either side: a non-chained locate takes the legacy
 * device_get_view_poses path untouched, preserving the raw-eye transport
 * contract in XrView.pose that external-window app math depends on.
 *
 * @ingroup ipc
 */
struct ipc_view_rig_info
{
	uint32_t rig_type;              //!< IPC_VIEW_RIG_*
	//! Display-plane / camera pose in the head device's TRACKING-ORIGIN space
	//! (the server's math frame). The app chains it in the LOCATE space; the
	//! client converts before sending and converts eye_world / raw.display_pose
	//! back on receipt - the server never sees the base space (#1370).
	struct xrt_pose pose;
	float virtual_display_height;   //!< Display rig only
	float perspective_factor;       //!< Display rig only
	float inv_convergence_distance; //!< Camera rig only
	float half_tan_vfov;            //!< Camera rig only
	float m2v;                      //!< Camera rig only — meters→world scale (0/unset → 1.0)
	float ipd_factor;               //!< Both rigs
	float parallax_factor;          //!< Both rigs
	//! Active rendering mode's view count (1 = mono/2D, 2 = stereo/3D). #521:
	//! the located view_count is the app's stereo view-config (always 2) and does
	//! NOT drop to 1 in 2D mode; OUTPUT_MODE doesn't cross IPC, so the server
	//! can't read the mode from the head device. The client (which owns the
	//! active mode) forwards it here so the server collapses to a centered eye in
	//! 2D. 0 = unknown → server falls back to the located view_count.
	uint32_t render_view_count;

	/*
	 * XR_DXR_display_zones P5 (ADR-027) — append-only past this point.
	 */

	//! Zone-scoped locate (XR_DXR_display_zones P5): nonzero when the
	//! client's locate chained an XrDisplayZoneDXR. The server rebases its
	//! resolved window metrics to the zone rect (u_canvas_apply_to_metrics)
	//! exactly like the in-process oxr_session.c zone block, so the Kooima
	//! meters, eye offsets, and the raw canvas rect all describe the zone.
	//! Zero on legacy / non-zone locates — byte-identical behavior.
	uint32_t zone_valid;
	int32_t zone_x_px; //!< Zone rect left, client-window pixels (y-down)
	int32_t zone_y_px; //!< Zone rect top, client-window pixels (y-down)
	int32_t zone_w_px; //!< Zone rect width in pixels
	int32_t zone_h_px; //!< Zone rect height in pixels

	/*
	 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9) — append-only past this point.
	 */

	//! The XrViewRigFollowDXR flags the app chained next to the descriptor
	//! (0 = absent). The SERVICE composes the travelled rig onto @ref pose,
	//! because the rig composer and its home live there. Inert on a
	//! workspace-override locate (the controller owns view geometry).
	uint64_t follow_flags;
};

// Append-only (spec 6): the follow flags ride after every earlier field.
static_assert(offsetof(struct ipc_view_rig_info, follow_flags) > offsetof(struct ipc_view_rig_info, zone_h_px),
              "ipc_view_rig_info::follow_flags must stay appended after zone_h_px");

/*!
 * XR_DXR_view_rig over IPC (#396 W7): the XrViewDisplayRawDXR payload,
 * gathered service-side from the same inputs the server rig math consumes —
 * the DP's full per-view eye set VERBATIM (one eye per active view; the DP
 * owns multi-view fill, the runtime never synthesizes), pre window/canvas
 * rebase, the per-client effective canvas (window metrics after
 * u_canvas_apply_to_metrics), the display-plane pose, and the DP sample
 * timestamp / tracking lock.
 *
 * @ingroup ipc
 */
struct ipc_view_raw_info
{
	struct xrt_vec3 eyes[XRT_MAX_VIEWS]; //!< Raw display-space eyes (verbatim)
	uint32_t eye_count;                  //!< Valid entries in eyes[]
	struct xrt_pose display_pose;        //!< Display plane pose in the locate space
	int32_t rect_x_px;                   //!< Effective canvas on the panel (display-relative px)
	int32_t rect_y_px;
	int32_t rect_w_px;
	int32_t rect_h_px;
	float size_w_m;       //!< Physical size of that canvas (meters)
	float size_h_m;
	int64_t sample_time_ns; //!< When the eyes were sampled (monotonic)
	uint32_t is_tracking;   //!< Physical tracker lock (bool on the wire)
	uint32_t valid;         //!< Raw block actually populated
};

/*!
 * XR_DXR_view_rig spec 4 (#2189): the canvas and PHYSICAL display plane the
 * server resolved for this locate's views, so the client maps rig-scoped hand
 * joints into the same frame without re-deriving the canvas from window rects.
 * @ref center / @ref orientation are what the server subtracted from / rotated
 * the eyes by (window + zone centre offset, window orientation); @ref plane is
 * the display plane BEFORE a rig pose replaced it, in the head device's
 * tracking-origin space (the server's math frame).
 *
 * @ingroup ipc
 */
struct ipc_view_rig_canvas
{
	uint32_t valid;
	float width_m;  //!< Kooima canvas width (after any portrait swap)
	float height_m; //!< Kooima canvas height — the display rig's m2v denominator
	struct xrt_vec3 center;
	struct xrt_quat orientation;
	uint32_t has_orientation;
	float nominal_y_m;
	float nominal_z_m;
	struct xrt_pose plane;
};

/*!
 * XR_DXR_view_rig over IPC (#396 W7): reply for session_locate_views_rig.
 * head_relation/fovs/poses are the SAME outputs the legacy
 * device_get_view_poses handler produces (same server code path, with the
 * rig overrides applied when one is chained); eye_world carries the
 * world-space rig eyes the in-process path writes into XrView.pose, valid
 * when rig_applied != IPC_VIEW_RIG_NONE.
 *
 * @ingroup ipc
 */
struct ipc_info_locate_views_rig
{
	struct xrt_space_relation head_relation;
	struct xrt_fov fovs[XRT_MAX_VIEWS];
	struct xrt_pose poses[XRT_MAX_VIEWS];
	struct xrt_vec3 eye_world[XRT_MAX_VIEWS];
	uint32_t rig_applied; //!< IPC_VIEW_RIG_* actually applied by the server
	struct ipc_view_raw_info raw;

	/*
	 * XR_DXR_depth_budget - append-only past this point.
	 *
	 * The rear depth budget is computed SERVICE-side, because the service is
	 * where the display processor (and therefore the background capture)
	 * lives. Phase 1 ships the transport and the workspace answer: a client
	 * of a service compositor is running under a workspace controller, which
	 * owns what is behind it, so the desktop is not showing through and the
	 * budget is unrestricted - today's behaviour, stated explicitly instead of
	 * left implicit.
	 */
	float rear_far_offset_vh; //!< vH; 0 = clip at the ZDP, 1000 = unrestricted
	uint32_t rear_state;      //!< enum u_rear_budget_state / XrRearDepthBudgetStateDXR
	float rear_cue;           //!< 0..1 background cue energy; 0 when no source

	/*
	 * XR_DXR_view_rig spec 4 (#2189) - append-only past this point.
	 */
	struct ipc_view_rig_canvas canvas;

	/*
	 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9) - append-only past this point.
	 */

	//! Nonzero when the service composed the travelled rig onto the
	//! forwarded pose (raw.display_pose / head_relation are then P').
	uint32_t follow_applied;
	//! The scaled travelled rig `S_k(L)` the service composed (identity when
	//! @ref follow_applied is 0): what the client composes onto a following
	//! rig-frame hand-joint locate's own pose.
	struct xrt_pose follow_scaled;
};

// The rig reply is one message: it must still fit the buffer with the canvas appended.
static_assert(sizeof(struct ipc_info_locate_views_rig) + 16 <= IPC_BUF_SIZE,
              "ipc_info_locate_views_rig no longer fits one IPC reply");
// Append-only (#2189): the canvas rides after every earlier field.
static_assert(offsetof(struct ipc_info_locate_views_rig, canvas) > offsetof(struct ipc_info_locate_views_rig, rear_cue),
              "ipc_info_locate_views_rig::canvas must stay appended after rear_cue");
// Append-only (spec 6): the follow result rides after the canvas.
static_assert(offsetof(struct ipc_info_locate_views_rig, follow_applied) >
                  offsetof(struct ipc_info_locate_views_rig, canvas),
              "ipc_info_locate_views_rig::follow_applied must stay appended after canvas");

struct ipc_pcm_haptic_buffer
{
	uint32_t num_samples;
	float sample_rate;
	bool append;
};
