// Copyright 2018-2024, Collabora, Ltd.
// Copyright 2023, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The objects representing OpenXR handles, and prototypes for internal functions used in the state tracker.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @author Korcan Hussein <korcan.hussein@collabora.com>
 * @ingroup oxr_main
 */

#pragma once

#include "xrt/xrt_space.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_tracking.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_screen.h"
#include "xrt/xrt_vulkan_includes.h"
#include "xrt/xrt_openxr_includes.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_config_have.h"

#include "os/os_threading.h"

#include "util/u_index_fifo.h"
#include "util/u_hashset.h"
#include "util/u_hashmap.h"
#include "util/u_screen_home.h"
#include "util/u_device.h"
#include "util/u_cursor_depth.h"
#include "util/u_stereo_comfort.h"
#include "util/u_window_visibility_report.h"
#include "util/u_tracking_any.h"
#include "util/u_mono_auto_2d.h"

#include "math/m_view_rig_point.h"

#include "oxr_extension_support.h"
#include "oxr_subaction.h"
#include "oxr_defines.h"
#include "oxr_frame_sync.h"
#include "oxr_views_change.h"

struct u_desktop_control; // XR_DXR_desktop_control (aux/desktop)

#if defined(XRT_HAVE_D3D11) || defined(XRT_HAVE_D3D12)
#include <dxgi.h>
#include <d3dcommon.h>
#endif

#ifdef XRT_FEATURE_RENDERDOC
#include "renderdoc_app.h"
#ifndef XRT_OS_WINDOWS
#include <dlfcn.h>
#endif // !XRT_OS_WINDOWS
#endif // XRT_FEATURE_RENDERDOC

#ifdef XRT_OS_ANDROID
#include "xrt/xrt_android.h"
#endif // #ifdef XRT_OS_ANDROID

#ifdef __cplusplus
extern "C" {
#endif


/*!
 * @defgroup oxr OpenXR state tracker
 *
 * Client application facing code.
 *
 * @ingroup xrt
 */

/*!
 * @brief Cast a pointer to an OpenXR handle in such a way as to avoid warnings.
 *
 * Avoids -Wpointer-to-int-cast by first casting to the same size int, then
 * promoting to the 64-bit int, then casting to the handle type. That's a lot of
 * no-ops on 64-bit, but a widening conversion on 32-bit.
 *
 * @ingroup oxr
 */
#define XRT_CAST_PTR_TO_OXR_HANDLE(HANDLE_TYPE, PTR) ((HANDLE_TYPE)(uint64_t)(uintptr_t)(PTR))

/*!
 * @brief Cast an OpenXR handle to a pointer in such a way as to avoid warnings.
 *
 * Avoids -Wint-to-pointer-cast by first casting to a 64-bit int, then to a
 * pointer-sized int, then to the desired pointer type. That's a lot of no-ops
 * on 64-bit, but a narrowing (!) conversion on 32-bit.
 *
 * @ingroup oxr
 */
#define XRT_CAST_OXR_HANDLE_TO_PTR(PTR_TYPE, HANDLE) ((PTR_TYPE)(uintptr_t)(uint64_t)(HANDLE))

/*!
 * @defgroup oxr_main OpenXR main code
 *
 * Gets called from @ref oxr_api functions and talks to devices and
 * @ref comp using @ref xrt_iface.
 *
 * @ingroup oxr
 * @{
 */


/*
 *
 * Forward declare structs.
 *
 */

struct xrt_instance;
struct oxr_logger;
struct oxr_extension_status;
struct oxr_instance;
struct oxr_system;
struct oxr_session;
struct oxr_event;
struct oxr_swapchain;
struct oxr_space;
struct oxr_action_set;
struct oxr_action;
struct oxr_debug_messenger;
struct oxr_handle_base;
struct oxr_subaction_paths;
struct oxr_action_attachment;
struct oxr_action_set_attachment;
struct oxr_action_input;
struct oxr_action_output;
struct oxr_dpad_state;
struct oxr_binding;
struct oxr_interaction_profile;
struct oxr_action_set_ref;
struct oxr_action_ref;
struct oxr_hand_tracker;
struct oxr_facial_tracker_htc;
struct oxr_face_tracker2_fb;
struct oxr_body_tracker_fb;
struct oxr_xdev_list;
struct oxr_plane_detector_ext;
struct oxr_local_3d_zone_ext;
struct oxr_lift_stream_dxr;
struct ipc_client_service_link;
struct oxr_stereo_camera_stream_dxr;

#define XRT_MAX_HANDLE_CHILDREN 256
#define OXR_MAX_BINDINGS_PER_ACTION 32

//! XR_DXR_display_zones: max zone-chained projection layers per frame
//! (ADR-027 — plugin-independent, compositor-side assembly).
//!
//! Zones do NOT each get their own atlas: every zone alpha-overs into the one
//! mode-sized atlas (draw_zones_pass), so this cap costs draw calls, not
//! surface area. It is therefore a deliberate API-level ceiling, not a pipeline
//! limit — the compositor's own budget (VK_ZONE_MAX_DRAWS) is kept at
//! this value x XRT_MAX_VIEWS so it can never bind first.
#define OXR_DISPLAY_ZONES_MAX_ZONES_3D 32

struct time_state;

/*!
 * Function pointer type for a handle destruction function.
 *
 * @relates oxr_handle_base
 */
typedef XrResult (*oxr_handle_destroyer)(struct oxr_logger *log, struct oxr_handle_base *hb);



/*
 *
 * Helpers
 *
 */

/*!
 * Safely copy an xrt_pose to an XrPosef.
 */
#define OXR_XRT_POSE_TO_XRPOSEF(FROM, TO)                                                                              \
	do {                                                                                                           \
		union {                                                                                                \
			struct xrt_pose xrt;                                                                           \
			XrPosef oxr;                                                                                   \
		} safe_copy = {FROM};                                                                                  \
		TO = safe_copy.oxr;                                                                                    \
	} while (false)

/*!
 * Safely copy an xrt_fov to an XrFovf.
 */
#define OXR_XRT_FOV_TO_XRFOVF(FROM, TO)                                                                                \
	do {                                                                                                           \
		union {                                                                                                \
			struct xrt_fov xrt;                                                                            \
			XrFovf oxr;                                                                                    \
		} safe_copy = {FROM};                                                                                  \
		TO = safe_copy.oxr;                                                                                    \
	} while (false)


static inline const char *
xr_action_type_to_str(XrActionType type)
{
	// clang-format off
		switch (type) {
	#define PRINT(name, value) \
		case name: return #name;
		XR_LIST_ENUM_XrActionType(PRINT)
	#undef PRINT
		default: return "XR_ACTION_TYPE_UNKNOWN";
		}
	// clang-format on
}

/*
 *
 * oxr_handle_base.c
 *
 */

/*!
 * Destroy the handle's object, as well as all child handles recursively.
 *
 * This should be how all handle-associated objects are destroyed.
 *
 * @public @memberof oxr_handle_base
 */
XrResult
oxr_handle_destroy(struct oxr_logger *log, struct oxr_handle_base *hb);

/*!
 * Returns a human-readable label for a handle state.
 *
 * @relates oxr_handle_base
 */
const char *
oxr_handle_state_to_string(enum oxr_handle_state state);

/*!
 *
 * @name oxr_instance.c
 * @{
 *
 */

/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_instance
 */
static inline XrInstance
oxr_instance_to_openxr(struct oxr_instance *inst)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrInstance, inst);
}

/*!
 * Creates a instance, does minimal validation of @p createInfo.
 *
 * @param[in]  log        Logger
 * @param[in]  createInfo OpenXR creation info.
 * @param[in]  extensions Parsed extension list to be enabled.
 * @param[out] out_inst   Pointer to pointer to a instance, returned instance.
 *
 * @public @static @memberof oxr_instance
 */
XrResult
oxr_instance_create(struct oxr_logger *log,
                    const XrInstanceCreateInfo *createInfo,
                    XrVersion major_minor,
                    const struct oxr_extension_status *extensions,
                    struct oxr_instance **out_inst);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_instance_get_properties(struct oxr_logger *log,
                            struct oxr_instance *inst,
                            XrInstanceProperties *instanceProperties);

#if XR_USE_TIMESPEC

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_instance_convert_time_to_timespec(struct oxr_logger *log,
                                      struct oxr_instance *inst,
                                      XrTime time,
                                      struct timespec *timespecTime);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_instance_convert_timespec_to_time(struct oxr_logger *log,
                                      struct oxr_instance *inst,
                                      const struct timespec *timespecTime,
                                      XrTime *time);
#endif // XR_USE_TIMESPEC

#ifdef XR_USE_PLATFORM_WIN32

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_instance_convert_time_to_win32perfcounter(struct oxr_logger *log,
                                              struct oxr_instance *inst,
                                              XrTime time,
                                              LARGE_INTEGER *win32perfcounterTime);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_instance_convert_win32perfcounter_to_time(struct oxr_logger *log,
                                              struct oxr_instance *inst,
                                              const LARGE_INTEGER *win32perfcounterTime,
                                              XrTime *time);

#endif // XR_USE_PLATFORM_WIN32

/*!
 * @}
 */

/*!
 *
 * @name oxr_path.c
 * @{
 *
 */

/*!
 * Initialize the path system.
 * @private @memberof oxr_instance
 */
XrResult
oxr_path_init(struct oxr_logger *log, struct oxr_instance *inst);

/*!
 * @public @memberof oxr_instance
 */
bool
oxr_path_is_valid(struct oxr_logger *log, struct oxr_instance *inst, XrPath path);

/*!
 * @public @memberof oxr_instance
 */
void *
oxr_path_get_attached(struct oxr_logger *log, struct oxr_instance *inst, XrPath path);

/*!
 * Get the path for the given string if it exists, or create it if it does not.
 *
 * @public @memberof oxr_instance
 */
XrResult
oxr_path_get_or_create(
    struct oxr_logger *log, struct oxr_instance *inst, const char *str, size_t length, XrPath *out_path);

/*!
 * Only get the path for the given string if it exists.
 *
 * @public @memberof oxr_instance
 */
XrResult
oxr_path_only_get(struct oxr_logger *log, struct oxr_instance *inst, const char *str, size_t length, XrPath *out_path);

/*!
 * Get a pointer and length of the internal string.
 *
 * The pointer has the same life time as the instance. The length is the number
 * of valid characters, not including the null termination character (but an
 * extra null byte is always reserved at the end so can strings can be given
 * to functions expecting null terminated strings).
 *
 * @public @memberof oxr_instance
 */
XrResult
oxr_path_get_string(
    struct oxr_logger *log, const struct oxr_instance *inst, XrPath path, const char **out_str, size_t *out_length);

/*!
 * Destroy the path system and all paths that the instance has created.
 *
 * @private @memberof oxr_instance
 */
void
oxr_path_destroy(struct oxr_logger *log, struct oxr_instance *inst);

/*!
 * @}
 */

/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_action_set
 */
static inline XrActionSet
oxr_action_set_to_openxr(struct oxr_action_set *act_set)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrActionSet, act_set);
}

/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_hand_tracker
 */
static inline XrHandTrackerEXT
oxr_hand_tracker_to_openxr(struct oxr_hand_tracker *hand_tracker)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrHandTrackerEXT, hand_tracker);
}

#ifdef OXR_HAVE_EXT_plane_detection
/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_plane_detector
 */
static inline XrPlaneDetectorEXT
oxr_plane_detector_to_openxr(struct oxr_plane_detector_ext *plane_detector)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrPlaneDetectorEXT, plane_detector);
}
#endif // OXR_HAVE_EXT_plane_detection

#ifdef OXR_HAVE_DXR_local_3d_zone
/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_local_3d_zone_ext
 */
static inline XrLocal3DZoneMaskDXR
oxr_local_3d_zone_to_openxr(struct oxr_local_3d_zone_ext *zone)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrLocal3DZoneMaskDXR, zone);
}
#endif // OXR_HAVE_DXR_local_3d_zone

#ifdef OXR_HAVE_EXT_view_configuration_views_change
/*!
 * Push an `XrEventDataViewConfigurationViewsChangedEXT` onto the instance event
 * queue (#1488). The standard successor to the bespoke doorbell above.
 *
 * Instance/system-scoped: the struct carries no XrSession, so this takes the
 * instance plus the two fields a conformant consumer filters on. @p stats is for
 * logging only - none of it is part of the event, which is a pure "re-enumerate"
 * doorbell. It carries the churn counters the hardware soak greps for on the
 * literal prefix "views-change:".
 *
 * MUST only be called when xrEnumerateViewConfigurationViews would now answer
 * differently; see @ref oxr_views_change_update, whose return value is the only
 * sanctioned trigger.
 */
XrResult
oxr_event_push_XrEventDataViewConfigurationViewsChangedEXT(struct oxr_logger *log,
                                                           struct oxr_instance *inst,
                                                           XrSystemId systemId,
                                                           XrViewConfigurationType viewConfigurationType,
                                                           const struct oxr_views_change_stats *stats);
#endif // OXR_HAVE_EXT_view_configuration_views_change

/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_action
 */
static inline XrAction
oxr_action_to_openxr(struct oxr_action *act)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrAction, act);
}

#ifdef OXR_HAVE_HTC_facial_tracking
/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_facial_tracker_htc
 */
static inline XrFacialTrackerHTC
oxr_facial_tracker_htc_to_openxr(struct oxr_facial_tracker_htc *face_tracker_htc)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrFacialTrackerHTC, face_tracker_htc);
}
#endif

#ifdef OXR_HAVE_FB_body_tracking
/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_facial_tracker_htc
 */
static inline XrBodyTrackerFB
oxr_body_tracker_fb_to_openxr(struct oxr_body_tracker_fb *body_tracker_fb)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrBodyTrackerFB, body_tracker_fb);
}
#endif

#ifdef OXR_HAVE_FB_face_tracking2
/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_face_tracker2_fb
 */
static inline XrFaceTracker2FB
oxr_face_tracker2_fb_to_openxr(struct oxr_face_tracker2_fb *face_tracker2_fb)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrFaceTracker2FB, face_tracker2_fb);
}
#endif
/*!
 *
 * @name oxr_input.c
 * @{
 *
 */

/*!
 * Helper function to classify subaction_paths.
 *
 * Sets all members of @p subaction_paths ( @ref oxr_subaction_paths ) as
 * appropriate based on the subaction paths found in the list.
 *
 * If no paths are provided, @p subaction_paths->any will be true.
 *
 * @return false if an invalid subaction path is provided.
 *
 * @public @memberof oxr_instance
 * @see oxr_subaction_paths
 */
bool
oxr_classify_subaction_paths(struct oxr_logger *log,
                             const struct oxr_instance *inst,
                             uint32_t subaction_path_count,
                             const XrPath *subaction_paths,
                             struct oxr_subaction_paths *subaction_paths_out);

/*!
 * Find the pose input for the set of subaction_paths
 *
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_pose_input(struct oxr_session *sess,
                          uint32_t act_key,
                          const struct oxr_subaction_paths *subaction_paths_ptr,
                          struct oxr_action_input **out_input);


/*
 *
 * oxr_conformance.c — XR_EXT_conformance_automation synthetic input.
 *
 */

/*!
 * Lazily initialize the session's conformance-automation state (mutex etc.).
 * Idempotent. Called from the entry points before mutating state.
 *
 * @public @memberof oxr_session
 */
XrResult
oxr_conformance_init(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Tear down the conformance-automation state. Safe to call on a session that
 * never used the extension (no-op when not inited).
 *
 * @public @memberof oxr_session
 */
void
oxr_conformance_teardown(struct oxr_session *sess);

/*!
 * Mark a top-level user path (device) active/inactive — xrSetInputDeviceActiveEXT.
 *
 * @public @memberof oxr_session
 */
XrResult
oxr_conformance_set_device_active(
    struct oxr_logger *log, struct oxr_session *sess, XrPath top_level_path, bool active);

/*!
 * Store a synthetic value (bool/float/vec2) for an input source — the
 * xrSetInputDeviceState*EXT family. @p type selects the union member in @p value.
 *
 * @public @memberof oxr_session
 */
XrResult
oxr_conformance_set_input_value(struct oxr_logger *log,
                                struct oxr_session *sess,
                                XrPath top_level_path,
                                XrPath source_path,
                                enum xrt_input_type type,
                                union xrt_input_value value);

/*!
 * Store a synthetic pose for an input source — xrSetInputDeviceLocationEXT.
 *
 * @public @memberof oxr_session
 */
XrResult
oxr_conformance_set_input_pose(struct oxr_logger *log,
                               struct oxr_session *sess,
                               XrPath top_level_path,
                               XrPath source_path,
                               struct xrt_pose pose);

/*!
 * Look up a value override for a bound input source. Returns true and fills the
 * out params when an override applies (extension enabled, override present, and
 * the owning device marked active). Called from the xrSyncActions hot path —
 * returns false immediately when the extension is disabled.
 *
 * @public @memberof oxr_session
 */
bool
oxr_conformance_lookup_value(struct oxr_session *sess,
                             XrPath source_path,
                             union xrt_input_value *out_value,
                             int64_t *out_timestamp);

/*!
 * Look up a pose override for a bound input source. Returns true and fills
 * @p out_relation when a pose override applies. Hot-path safe like
 * @ref oxr_conformance_lookup_value.
 *
 * @public @memberof oxr_session
 */
bool
oxr_conformance_lookup_pose(struct oxr_session *sess,
                            XrPath source_path,
                            struct xrt_space_relation *out_relation);


/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_action_set_create(struct oxr_logger *log,
                      struct oxr_instance *inst,
                      const XrActionSetCreateInfo *createInfo,
                      struct oxr_action_set **out_act_set);

/*!
 * @public @memberof oxr_action
 */
XrResult
oxr_action_create(struct oxr_logger *log,
                  struct oxr_action_set *act_set,
                  const XrActionCreateInfo *createInfo,
                  struct oxr_action **out_act);

/*!
 * @public @memberof oxr_session
 * @see oxr_action_set
 */
XrResult
oxr_session_attach_action_sets(struct oxr_logger *log,
                               struct oxr_session *sess,
                               const XrSessionActionSetsAttachInfo *bindInfo);


XrResult
oxr_session_update_action_bindings(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Given an action act_key, look up the @ref oxr_action_attachment of
 * the associated action in the given Session.
 *
 * @private @memberof oxr_session
 */
void
oxr_session_get_action_attachment(struct oxr_session *sess,
                                  uint32_t act_key,
                                  struct oxr_action_attachment **out_act_attached);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_sync_data(struct oxr_logger *log,
                     struct oxr_session *sess,
                     uint32_t countActionSets,
                     const XrActiveActionSet *actionSets,
                     const XrActiveActionSetPrioritiesEXT *activePriorities);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_enumerate_bound_sources(struct oxr_logger *log,
                                   struct oxr_session *sess,
                                   uint32_t act_key,
                                   uint32_t sourceCapacityInput,
                                   uint32_t *sourceCountOutput,
                                   XrPath *sources);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_boolean(struct oxr_logger *log,
                       struct oxr_session *sess,
                       uint32_t act_key,
                       struct oxr_subaction_paths subaction_paths,
                       XrActionStateBoolean *data);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_vector1f(struct oxr_logger *log,
                        struct oxr_session *sess,
                        uint32_t act_key,
                        struct oxr_subaction_paths subaction_paths,
                        XrActionStateFloat *data);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_vector2f(struct oxr_logger *log,
                        struct oxr_session *sess,
                        uint32_t act_key,
                        struct oxr_subaction_paths subaction_paths,
                        XrActionStateVector2f *data);
/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_pose(struct oxr_logger *log,
                    struct oxr_session *sess,
                    uint32_t act_key,
                    struct oxr_subaction_paths subaction_paths,
                    XrActionStatePose *data);
/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_apply_haptic_feedback(struct oxr_logger *log,
                                 struct oxr_session *sess,
                                 uint32_t act_key,
                                 struct oxr_subaction_paths subaction_paths,
                                 const XrHapticBaseHeader *hapticEvent);
/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_stop_haptic_feedback(struct oxr_logger *log,
                                struct oxr_session *sess,
                                uint32_t act_key,
                                struct oxr_subaction_paths subaction_paths);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_hand_tracker_create(struct oxr_logger *log,
                        struct oxr_session *sess,
                        const XrHandTrackerCreateInfoEXT *createInfo,
                        struct oxr_hand_tracker **out_hand_tracker);

/*!
 * @}
 */

/*!
 *
 * @name oxr_binding.c
 * @{
 *
 */

/*!
 * Find the best matching profile for the given @ref xrt_device.
 *
 * @param      log   Logger.
 * @param      sess  Session.
 * @param      xdev  Can be null.
 * @param[out] out_p Returned interaction profile.
 *
 * @public @memberof oxr_session
 */
void
oxr_find_profile_for_device(struct oxr_logger *log,
                            struct oxr_session *sess,
                            struct xrt_device *xdev,
                            struct oxr_interaction_profile **out_p);

bool
oxr_get_profile_for_device_name(struct oxr_logger *log,
                                struct oxr_session *sess,
                                enum xrt_device_name name,
                                struct oxr_interaction_profile **out_p);

struct oxr_interaction_profile *
oxr_clone_profile(const struct oxr_interaction_profile *src_profile);

/*!
 * Free all memory allocated by the binding system.
 *
 * @public @memberof oxr_instance
 */
void
oxr_binding_destroy_all(struct oxr_logger *log, struct oxr_instance *inst);

/*!
 * Free all memory allocated by the binding system.
 *
 * @public @memberof oxr_instance
 */
void
oxr_session_binding_destroy_all(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Find all bindings that is the given action key is bound to.
 * @public @memberof oxr_interaction_profile
 */
void
oxr_binding_find_bindings_from_act_key(struct oxr_logger *log,
                                       struct oxr_interaction_profile *profile,
                                       uint32_t key,
                                       size_t max_binding_count,
                                       struct oxr_binding **out_bindings,
                                       size_t *out_binding_count);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_action_suggest_interaction_profile_bindings(struct oxr_logger *log,
                                                struct oxr_instance *inst,
                                                const XrInteractionProfileSuggestedBinding *suggestedBindings,
                                                struct oxr_dpad_state *state);

/*!
 * @public @memberof oxr_instance
 */
XrResult
oxr_action_get_current_interaction_profile(struct oxr_logger *log,
                                           struct oxr_session *sess,
                                           XrPath topLevelUserPath,
                                           XrInteractionProfileState *interactionProfile);

/*!
 * @public @memberof oxr_session
 */
XrResult
oxr_action_get_input_source_localized_name(struct oxr_logger *log,
                                           struct oxr_session *sess,
                                           const XrInputSourceLocalizedNameGetInfo *getInfo,
                                           uint32_t bufferCapacityInput,
                                           uint32_t *bufferCountOutput,
                                           char *buffer);

/*!
 * @}
 */


/*!
 *
 * @name oxr_dpad.c
 * @{
 *
 */

/*!
 * Initialises a dpad state, has to be zero init before a call to this function.
 *
 * @public @memberof oxr_dpad_state_get
 */
bool
oxr_dpad_state_init(struct oxr_dpad_state *state);

/*!
 * Look for a entry in the state for the given action set key,
 * returns NULL if no entry has been made for that action set.
 *
 * @public @memberof oxr_dpad_state_get
 */
struct oxr_dpad_entry *
oxr_dpad_state_get(struct oxr_dpad_state *state, uint64_t key);

/*!
 * Look for a entry in the state for the given action set key,
 * allocates a new entry if none was found.
 *
 * @public @memberof oxr_dpad_state_get
 */
struct oxr_dpad_entry *
oxr_dpad_state_get_or_add(struct oxr_dpad_state *state, uint64_t key);

/*!
 * Frees all state and entries attached to this dpad state.
 *
 * @public @memberof oxr_dpad_state_get
 */
void
oxr_dpad_state_deinit(struct oxr_dpad_state *state);

/*!
 * Clones all oxr_dpad_state
 * @param dst_dpad_state destination of cloning
 * @param src_dpad_state source of cloning
 * @public @memberof oxr_dpad_state_clone
 */
bool
oxr_dpad_state_clone(struct oxr_dpad_state *dst_dpad_state, const struct oxr_dpad_state *src_dpad_state);


/*!
 * @}
 */


/*!
 *
 * @name oxr_session.c
 * @{
 *
 */

/*!
 * To go back to a OpenXR object.
 *
 * @relates oxr_session
 */
static inline XrSession
oxr_session_to_openxr(struct oxr_session *sess)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrSession, sess);
}

XrResult
oxr_session_create(struct oxr_logger *log,
                   struct oxr_system *sys,
                   const XrSessionCreateInfo *createInfo,
                   struct oxr_session **out_session);

XrResult
oxr_session_enumerate_formats(struct oxr_logger *log,
                              struct oxr_session *sess,
                              uint32_t formatCapacityInput,
                              uint32_t *formatCountOutput,
                              int64_t *formats);

/*!
 * Change the state of the session, queues a event.
 */
void
oxr_session_change_state(struct oxr_logger *log, struct oxr_session *sess, XrSessionState state, XrTime time);

XrResult
oxr_session_begin(struct oxr_logger *log, struct oxr_session *sess, const XrSessionBeginInfo *beginInfo);

XrResult
oxr_session_end(struct oxr_logger *log, struct oxr_session *sess);

#ifdef XRT_OS_ANDROID
/*!
 * P2b: report this session's 2D/3D and tracking state to the runtime's session
 * registry, on change only (oxr_session_status.c). tick is rate-limited to 1 Hz and
 * runs from xrEndFrame; state_changed sends at once; end removes the session.
 */
void
oxr_session_status_tick(struct oxr_session *sess);
void
oxr_session_status_state_changed(struct oxr_session *sess);
void
oxr_session_status_end(struct oxr_session *sess);
#endif

XrResult
oxr_session_request_exit(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Fill @p out_metrics with this session's live display/window geometry
 * (per-client; window_pixel_* is the shell-driven tile pixel rect, updated on
 * resize). Backs xrGetWorkspaceTileSizeDXR (#225). Returns false and leaves
 * out_metrics->valid = false when unavailable.
 */
bool
oxr_session_get_window_metrics(struct oxr_session *sess, struct xrt_window_metrics *out_metrics);

/*!
 * Same answer as @ref oxr_session_get_window_metrics, served from
 * @ref oxr_session::last_window_metrics when that sample is younger than
 * @ref OXR_VIEWS_CHANGE_WM_MAX_AGE_NS, else by calling through (which
 * also refreshes the cache).
 *
 * Use this on the per-frame path. Over IPC the uncached call is a round trip.
 */
bool
oxr_session_get_window_metrics_cached(struct oxr_session *sess, struct xrt_window_metrics *out_metrics);

#ifdef OXR_HAVE_DXR_display_info
/*!
 * Request display mode switch (2D/3D).
 */
XrResult
oxr_session_request_display_mode(struct oxr_logger *log, struct oxr_session *sess, bool enable_3d);

/*!
 * Push the active CONTENT rendering mode (the atlas recipe, ADR-028) to the
 * out-of-process server (#553). No-op for in-process sessions (the head device
 * is the mode authority there) and bridge-relay sessions. Deliberately a
 * separate channel from @ref oxr_session_request_display_mode — mode and
 * hardware state are orthogonal.
 */
void
oxr_session_push_rendering_mode_ipc(struct oxr_session *sess, uint32_t mode_index);

/*!
 * Auto hardware 2D on a flat stereo submission (util/u_mono_auto_2d.h): call
 * once per submitted frame, after the layers are verified. Classifies the
 * frame, runs the hysteresis and, on an edge, asks the compositor to hold the
 * panel in 2D (flat, no weave) or to release the hold. One WARN per edge.
 */
void
oxr_session_mono_auto_2d_frame(struct oxr_logger *log,
                               struct oxr_session *sess,
                               const XrFrameEndInfo *frameEndInfo,
                               uint64_t now_ns);

/*!
 * The app made an explicit display-mode choice: mark the session so auto-2D
 * never engages again, and release it if it is engaged. With @p push_event the
 * hardware-state event is sent when the release moves the panel back to 3D;
 * the explicit-request callers that send their own event pass false.
 * Returns true when auto-2D was engaged.
 */
bool
oxr_session_mono_auto_2d_explicit(struct oxr_logger *log, struct oxr_session *sess, bool push_event);

/*!
 * ADR-062 D1: is this session's window hidden right now? In-process native
 * compositors only (their tracker's debounced verdict); false otherwise — an
 * out-of-process session hears the panel state from the service's events.
 */
bool
oxr_session_window_hidden(struct oxr_session *sess);

/*!
 * ADR-062 D1 observability: on a visibility edge of an in-process session's
 * window, report the real hardware state with
 * XrEventDataHardwareDisplayStateChangedDXR — 2D when the runtime drops the
 * lens of a session that wants 3D, 3D when it restores it. Called from
 * xrPollEvent and xrEndFrame; one atomic load when nothing changed. The
 * session's own choice (@ref oxr_session::hardware_display_3d) is never
 * changed here.
 */
void
oxr_session_visibility_poll(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * ADR-062 D4 (XR_DXR_window_visibility): read the opt-in
 * (XrSessionWindowVisibilityInfoDXR) and the debug force lever at session
 * create. One WARN when the force lever applies to this session.
 */
void
oxr_session_window_visibility_init(struct oxr_logger *log, struct oxr_session *sess, const XrSessionCreateInfo *createInfo);

/*!
 * ADR-062 D4: take a window-visibility verdict (from the in-process
 * compositor's tracker, or a service XRT_SESSION_EVENT_WINDOW_VISIBILITY_CHANGE):
 * queue XrEventDataWindowVisibilityChangedDXR on a change the app has not
 * heard, and decide the demotion (@ref oxr_session::window_visibility). Under
 * sessions_mutex (the poll), so the state machine reads a settled flag.
 */
void
oxr_session_window_visibility_apply(struct oxr_logger *log, struct oxr_session *sess, const struct u_wv_report *r);

/*!
 * ADR-062 D4: the in-process verdict, once per xrPollEvent, for a session the
 * extension or the force lever covers. A no-op otherwise, and for a session
 * with no tracked window (out-of-process sessions hear the service instead).
 */
void
oxr_session_window_visibility_poll(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Push the session's eye-tracking control mode (MANAGED=0 / MANUAL=1) to the
 * display processor (#522). Best-effort policy hint; the DP enacts whatever the
 * vendor advertised. Routed in-process via the native compositor or
 * out-of-process via IPC to the server DP.
 */
void
oxr_session_set_eye_tracking_mode(struct oxr_session *sess, uint32_t mode);
#endif

#ifdef OXR_HAVE_DXR_view_rig
/*!
 * XR_DXR_view_rig (#396 W7): parse + clamp a workspace-controller rig override
 * (NULL clears) and push it to the system compositor. Caller must already have
 * verified the session is the active workspace controller.
 */
XrResult
oxr_session_set_workspace_view_rig(struct oxr_logger *log, struct oxr_session *sess, const void *rig);
#endif

XRT_CHECK_RESULT XrResult
oxr_session_poll(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Multi-screen M3: take this frame's per-segment view routing (what the last
 * SPLITTING xrLocateViews of the frame handed out; count 0 when none split)
 * and reset the record for the next frame. Called once per xrEndFrame.
 */
void
oxr_session_take_segment_view_routing(struct oxr_session *sess, struct xrt_segment_view_routing *out);

/*!
 * @param weave_window_id The service's id of the XR_DXR_weave v27 window the views
 *        are framed for (ADR-067); 0 = the session's own window, as ever.
 */
XrResult
oxr_session_locate_views(struct oxr_logger *log,
                         struct oxr_session *sess,
                         const XrViewLocateInfo *viewLocateInfo,
                         uint32_t weave_window_id,
                         XrViewState *viewState,
                         uint32_t viewCapacityInput,
                         uint32_t *viewCountOutput,
                         XrView *views);

/*!
 * The ONE composition-layer frame conversion (#1594): re-express a pose given
 * in some OpenXR space into the frame every native compositor consumes — the
 * head device's TRACKING-ORIGIN ("root") space, which is also the frame
 * `xrt_layer_projection_view_data::pose` arrives in.
 *
 * `handle_space()` in oxr_session_frame_end.c is a forwarder onto this, and so
 * is the per-view camera loop in @ref oxr_session_frame_view_cameras — a
 * frame's cameras and its layer poses therefore cannot land in different
 * frames, by construction rather than by two transforms agreeing.
 *
 * VIEW is not special-cased: `xso->semantic.view` is a pose space on the head,
 * so the generic @ref oxr_space_locate_device call inside yields
 * `T_root_head ∘ view_space_offset ∘ spc->pose ∘ P` (#1607). Do NOT compose
 * @ref oxr_space_ref_offset on top of the result — it is already applied as the
 * locate's base offset (#1502), and a caller that applies it again re-introduces
 * the head-pose error with the opposite sign.
 *
 * @param spc       The space @p pose_ptr is expressed in.
 * @param pose_ptr  The pose, in that space. Orientation need not be normalised.
 * @param timestamp The frame's predicted display time (XrTime).
 * @param[out] out_pose The pose in the head xdev's tracking-origin frame;
 *                      untouched on a false return.
 * @return false when the head could not be located in @p spc (the layer, or the
 *         camera, is dropped). A VIEW-space pose degrades to the pre-#1594
 *         head-relative composition instead, behind a once-latched warning.
 */
bool
oxr_session_layer_pose_in_compositor_frame(struct oxr_logger *log,
                                           struct oxr_session *sess,
                                           struct oxr_space *spc,
                                           const struct xrt_pose *pose_ptr,
                                           XrTime timestamp,
                                           struct xrt_pose *out_pose);

/*!
 * #1580: this frame's per-view cameras for the compositor, in the ROOT frame
 * every layer pose is expressed in (#1594 — see
 * @ref oxr_session_layer_pose_in_compositor_frame, which each located view is
 * run through here).
 *
 * A second CALLER of @ref oxr_session_locate_views, never a change to it — the
 * located view depends on session state (the chained / qwerty view rig, the
 * external-window flag, the zone chain, the head device pose) that no
 * compositor can re-derive. Publishes nothing: the #1502 VIEW-space offset is
 * snapshotted and restored around the call. See the long comment at the
 * definition.
 *
 * @param display_time  The frame's predicted display time (XrTime).
 * @param[out] out_count    Views written; 0 when this frame has no usable view
 *                          state (warm-up, no valid pose bits) — NOT an error.
 * @param[out] out_cameras  At least @ref XRT_MAX_VIEWS entries.
 */
XrResult
oxr_session_frame_view_cameras(struct oxr_logger *log,
                               struct oxr_session *sess,
                               XrTime display_time,
                               uint32_t *out_count,
                               struct xrt_frame_view_camera *out_cameras);

XrResult
oxr_session_frame_wait(struct oxr_logger *log, struct oxr_session *sess, XrFrameState *frameState);

XrResult
oxr_session_frame_begin(struct oxr_logger *log, struct oxr_session *sess);

XrResult
oxr_session_frame_end(struct oxr_logger *log, struct oxr_session *sess, const XrFrameEndInfo *frameEndInfo);

#ifdef OXR_HAVE_DXR_cursor_depth
/*!
 * XR_DXR_cursor_depth v2 (ADR-046 Phase 3a): hand a depth-patch read request
 * to the session's native compositor, for its next commit.
 *
 * @return false if this session's compositor cannot read submitted depth.
 */
bool
oxr_session_cursor_depth_hand_request(struct oxr_session *sess, const struct u_cursor_depth_patch_request *req);

/*!
 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): can this session's
 * compositor draw the cursor?
 */
bool
oxr_session_cursor_draw_supported(struct oxr_session *sess);

/*!
 * XR_DXR_cursor_depth v5: hand a cursor draw request to the session's native
 * compositor, for its next commit.
 *
 * @return false if this session's compositor cannot draw the cursor.
 */
bool
oxr_session_cursor_draw_hand_request(struct oxr_session *sess, const struct u_cursor_draw_request *req);

/*!
 * XR_DXR_cursor_depth v7 (ADR-046 Amendment 3): hand a disparity-measure
 * request to the session's native compositor, for its next commit.
 *
 * @return false if this session's compositor cannot measure.
 */
bool
oxr_session_cursor_measure_hand_request(struct oxr_session *sess, const struct u_cursor_measure_request *req);
#endif

XrResult
oxr_session_hand_joints(struct oxr_logger *log,
                        struct oxr_hand_tracker *hand_tracker,
                        const XrHandJointsLocateInfoEXT *locateInfo,
                        XrHandJointLocationsEXT *locations);

/*
 * Gets the body pose in the base space.
 */
XrResult
oxr_get_base_body_pose(struct oxr_logger *log,
                       const struct xrt_body_joint_set *body_joint_set,
                       struct oxr_space *base_spc,
                       struct xrt_device *body_xdev,
                       XrTime at_time,
                       struct xrt_space_relation *out_base_body);

XrResult
oxr_session_apply_force_feedback(struct oxr_logger *log,
                                 struct oxr_hand_tracker *hand_tracker,
                                 const XrForceFeedbackCurlApplyLocationsMNDX *locations);

#ifdef OXR_HAVE_KHR_android_thread_settings
XrResult
oxr_session_android_thread_settings(struct oxr_logger *log,
                                    struct oxr_session *sess,
                                    XrAndroidThreadTypeKHR threadType,
                                    uint32_t threadId);
#endif // OXR_HAVE_KHR_android_thread_settings

#ifdef OXR_HAVE_KHR_visibility_mask
XrResult
oxr_session_get_visibility_mask(struct oxr_logger *log,
                                struct oxr_session *session,
                                XrVisibilityMaskTypeKHR visibilityMaskType,
                                uint32_t viewIndex,
                                XrVisibilityMaskKHR *visibilityMask);

XrResult
oxr_event_push_XrEventDataVisibilityMaskChangedKHR(struct oxr_logger *log,
                                                   struct oxr_session *sess,
                                                   XrViewConfigurationType viewConfigurationType,
                                                   uint32_t viewIndex);
#endif // OXR_HAVE_KHR_visibility_mask

#ifdef OXR_HAVE_EXT_performance_settings
XrResult
oxr_session_set_perf_level(struct oxr_logger *log,
                           struct oxr_session *sess,
                           XrPerfSettingsDomainEXT domain,
                           XrPerfSettingsLevelEXT level);
#endif // OXR_HAVE_EXT_performance_settings

/*
 *
 * oxr_space.c
 *
 */

/*!
 * To go back to a OpenXR object.
 */
static inline XrSpace
oxr_space_to_openxr(struct oxr_space *spc)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrSpace, spc);
}

XrResult
oxr_space_action_create(struct oxr_logger *log,
                        struct oxr_session *sess,
                        uint32_t key,
                        const XrActionSpaceCreateInfo *createInfo,
                        struct oxr_space **out_space);

XrResult
oxr_space_get_reference_bounds_rect(struct oxr_logger *log,
                                    struct oxr_session *sess,
                                    XrReferenceSpaceType referenceSpaceType,
                                    XrExtent2Df *bounds);

XrResult
oxr_space_reference_create(struct oxr_logger *log,
                           struct oxr_session *sess,
                           const XrReferenceSpaceCreateInfo *createInfo,
                           struct oxr_space **out_space);

/*!
 * Monado special space that always points to a specific @ref xrt_device and
 * pose, useful when you want to bypass the action binding system for instance.
 */
XrResult
oxr_space_xdev_pose_create(struct oxr_logger *log,
                           struct oxr_session *sess,
                           struct xrt_device *xdev,
                           enum xrt_input_name name,
                           const struct xrt_pose *pose,
                           struct oxr_space **out_space);

#ifdef OXR_HAVE_DXR_display_info
/*!
 * XR_DXR_display_info v22: a DISPLAY space for one enumerated display. In v22
 * every display space resolves to the session's single display plane (the
 * pose XrViewDisplayRawDXR::displayPlanePose reports); per-display poses
 * arrive with per-screen DISPLAY poses (multi-screen M3).
 */
XrResult
oxr_space_display_create(struct oxr_logger *log,
                         struct oxr_session *sess,
                         const XrDisplaySpaceCreateInfoDXR *createInfo,
                         struct oxr_space **out_space);
#endif

XrResult
oxr_space_locate(
    struct oxr_logger *log, struct oxr_space *spc, struct oxr_space *baseSpc, XrTime time, XrSpaceLocation *location);

XrResult
oxr_spaces_locate(struct oxr_logger *log,
                  struct oxr_space **spcs,
                  uint32_t spc_count,
                  struct oxr_space *baseSpc,
                  XrTime time,
                  XrSpaceLocations *locations);

/*!
 * Locate the @ref xrt_device in the given base space, useful for implementing
 * hand tracking location look ups and the like.
 *
 * @param      log          Logging struct.
 * @param      xdev         Device to locate in the base space.
 * @param      baseSpc      Base space where the device is to be located.
 * @param[in]  time         Time in OpenXR domain.
 * @param[out] out_relation Returns T_base_xdev, aka xdev in base space.
 *
 * @return Any errors, XR_SUCCESS, pose might not be valid on XR_SUCCESS.
 */
XRT_CHECK_RESULT XrResult
oxr_space_locate_device(struct oxr_logger *log,
                        struct xrt_device *xdev,
                        struct oxr_space *baseSpc,
                        XrTime time,
                        struct xrt_space_relation *out_relation);

/*!
 * The canvas scale a RIG_LOCAL device located in @p baseSpc still owes on top
 * of the rigid placement @ref oxr_space_locate_device applies (ADR-034
 * Amendment 7): a relation rigidly placed at `plane o L` becomes
 * `plane o (s L)` by m_view_rig_scale_relation about @p out_origin (the
 * plane's position in @p baseSpc) with @p out_scale = s. For a relation that
 * is only composed AFTER the device is located — hand joints.
 *
 * Returns false (and @p out_scale = 1) when nothing is owed: no re-base for
 * the session, s = 1, or a RIG_LOCAL base space (its own placement cancels).
 */
bool
oxr_space_rig_local_scale(
    struct oxr_logger *log, struct oxr_space *baseSpc, XrTime time, struct xrt_vec3 *out_origin, float *out_scale);

/*!
 * #1502: the offset the space overseer must be handed for @p spc.
 *
 * This is the app's `poseInReferenceSpace` for every space but VIEW; for VIEW
 * it is @ref oxr_session::view_space_offset composed with it, so the located
 * VIEW space is the eye centroid the spec asks for rather than the display
 * plane. Call it wherever `spc->pose` used to be passed as the overseer's
 * `offset` / `base_offset` — on BOTH legs, or the two views of VIEW disagree.
 *
 * @param      spc        The space whose overseer offset is wanted.
 * @param[out] out_offset The offset to hand the overseer.
 */
void
oxr_space_ref_offset(struct oxr_space *spc, struct xrt_pose *out_offset);

/*!
 * #1502: read the session's VIEW-space eye-centroid offset (thread safe).
 */
void
oxr_session_get_view_space_offset(struct oxr_session *sess, struct xrt_pose *out_offset);

/*!
 * Where this session places a RIG_LOCAL pose L (input-provider-discovery.md
 * §4b.4): L lands at `out_plane o (s L)` in the head's tracking-origin space,
 * s = @p out_scale.
 *
 * - The latest view locate chained a rig: @p out_plane is where that rig put
 *   the display plane (oxr_session::rig_canvas::rig_plane_origin — the CANVAS
 *   centre for a session that owns its canvas). Returns true.
 * - No rig, a session that owns its canvas (external window, not a bridge
 *   relay): the canvas pose on the physical plane (identity at the head's
 *   tracking origin for these sessions). Returns false.
 * - Otherwise identity. Returns false.
 *
 * @p out_scale is the canvas's RIG_LOCAL scale (m_view_rig_canvas_scale) for
 * a session that owns its canvas, else 1. The canvas is the latest view
 * locate's; before the first one, the session's own (in-process only).
 */
bool
oxr_session_get_rig_local_plane(struct oxr_session *sess, struct xrt_pose *out_plane, float *out_scale);

/*!
 * Where this session places a RIG_LOCAL_PHYSICAL pose L (ADR-034 Amendment 8,
 * input-provider-discovery.md §4b.4a): a physical point of the glass, at
 * `scale(out_scale_origin, out_scale) of (out_plane o L)` in the head's
 * tracking-origin space.
 *
 * - The latest view locate chained a rig (not a bridge relay): the rig's glass
 *   placement (oxr_session::rig_canvas::phys_plane_origin & co.). Returns true.
 * - Otherwise the physical plane itself: identity, scale 1 — the plane of an
 *   external-window / bridge-relay session's raw display-plane views. Returns
 *   false (a runtime-window session then needs no correction at all).
 */
bool
oxr_session_get_rig_local_physical_plane(struct oxr_session *sess,
                                         struct xrt_pose *out_plane,
                                         struct xrt_pose *out_scale_origin,
                                         float *out_scale);

/*!
 * #1502: publish the session's VIEW-space eye-centroid offset (thread safe).
 * Only @ref oxr_session_locate_views calls this.
 */
void
oxr_session_set_view_space_offset(struct oxr_session *sess, const struct xrt_pose *offset);


/*
 *
 * oxr_swapchain.c
 *
 */

/*!
 * To go back to a OpenXR object.
 */
static inline XrSwapchain
oxr_swapchain_to_openxr(struct oxr_swapchain *sc)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrSwapchain, sc);
}


/*
 *
 * oxr_messenger.c
 *
 */

/*!
 * To go back to a OpenXR object.
 */
static inline XrDebugUtilsMessengerEXT
oxr_messenger_to_openxr(struct oxr_debug_messenger *mssngr)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrDebugUtilsMessengerEXT, mssngr);
}

XrResult
oxr_create_messenger(struct oxr_logger *,
                     struct oxr_instance *inst,
                     const XrDebugUtilsMessengerCreateInfoEXT *,
                     struct oxr_debug_messenger **out_mssngr);
XrResult
oxr_destroy_messenger(struct oxr_logger *log, struct oxr_debug_messenger *mssngr);


/*
 *
 * oxr_system.c
 *
 */

XrResult
oxr_system_select(struct oxr_logger *log,
                  struct oxr_system **systems,
                  uint32_t system_count,
                  XrFormFactor form_factor,
                  struct oxr_system **out_selected);

XrResult
oxr_system_fill_in(struct oxr_logger *log,
                   struct oxr_instance *inst,
                   XrSystemId systemId,
                   uint32_t view_count,
                   struct oxr_system *sys);

XrResult
oxr_system_verify_id(struct oxr_logger *log, const struct oxr_instance *inst, XrSystemId systemId);

XrResult
oxr_system_get_by_id(struct oxr_logger *log,
                     struct oxr_instance *inst,
                     XrSystemId systemId,
                     struct oxr_system **system);

XrResult
oxr_system_get_properties(struct oxr_logger *log, struct oxr_system *sys, XrSystemProperties *properties);

/*!
 * Multi-screen M1: the system's screens (`xrt_instance::enumerate_displays`,
 * in-process or over IPC). Never empty while the system has display info: an
 * instance that cannot enumerate yields one screen synthesized from
 * `xsysc->info`, flagged SYSTEM_DEFAULT.
 */
void
oxr_system_get_screens(struct oxr_system *sys, struct xrt_screen_list *out_list);

/*!
 * #2305: a whole copy of the system compositor info (`xsysc->info`) that a
 * display hotplug cannot tear. The claim sweep rewrites the info's DP registry
 * and panel desktop rect in place on its own thread, so the copy is taken
 * through `xrt_instance::get_display_snapshot`, under the lock the sweep
 * holds; an instance without a live sweep gets a plain copy (nothing rewrites
 * it there). False when the system has no compositor.
 */
bool
oxr_system_get_info(struct oxr_system *sys, struct xrt_system_compositor_info *out_info);

/*!
 * Hand the session's in-process compositor the screens + the registry they
 * were built from (one snapshot). Session create, and every display-topology
 * change (ADR-047 Amendment 8).
 */
void
oxr_session_push_screens(struct oxr_logger *log, struct oxr_session *sess, bool initial);

/*!
 * Per frame (xrBeginFrame): pick up a display-topology change — re-push the
 * screens and queue XrEventDataDisplaysChangedDXR (ADR-047 Amendment 8).
 */
void
oxr_session_poll_display_topology(struct oxr_logger *log, struct oxr_session *sess);

#ifdef OXR_HAVE_DXR_display_info
//! xrEnumerateDisplaysDXR (XR_DXR_display_info v22).
XrResult
oxr_system_enumerate_displays(struct oxr_logger *log,
                              struct oxr_system *sys,
                              uint32_t displayCapacityInput,
                              uint32_t *displayCountOutput,
                              XrDisplayDXR *displays);
#endif

/*!
 * #1486: is @p type one of the primary view configurations this system
 * advertises? Writes the view count that type reports to @p out_view_count
 * (may be NULL) and returns true; returns false and writes nothing otherwise.
 */
bool
oxr_system_lookup_view_config(const struct oxr_system *sys, XrViewConfigurationType type, uint32_t *out_view_count);

XrResult
oxr_system_enumerate_view_confs(struct oxr_logger *log,
                                struct oxr_system *sys,
                                uint32_t viewConfigurationTypeCapacityInput,
                                uint32_t *viewConfigurationTypeCountOutput,
                                XrViewConfigurationType *viewConfigurationTypes);

XrResult
oxr_system_enumerate_blend_modes(struct oxr_logger *log,
                                 struct oxr_system *sys,
                                 XrViewConfigurationType viewConfigurationType,
                                 uint32_t environmentBlendModeCapacityInput,
                                 uint32_t *environmentBlendModeCountOutput,
                                 XrEnvironmentBlendMode *environmentBlendModes);

XrResult
oxr_system_get_view_conf_properties(struct oxr_logger *log,
                                    struct oxr_system *sys,
                                    XrViewConfigurationType viewConfigurationType,
                                    XrViewConfigurationProperties *configurationProperties);

/*!
 * #1488: is the DXR_VIEWS_CHANGE_LIVE kill switch on?
 *
 * The option itself is read by DEBUG_GET_ONCE_BOOL_OPTION in oxr_system.c and
 * nowhere else (those caches are per translation unit). oxr_session_frame_end.c
 * consults it through here, because a runtime whose enumerate answer cannot
 * move must not ring the doorbell either.
 *
 * @public @memberof oxr_system
 */
bool
oxr_system_views_change_live_enabled(void);

/*!
 * #1499: is the DXR_MODE_FLOOR kill switch on?
 *
 * The option itself is read by DEBUG_GET_ONCE_BOOL_OPTION in oxr_session.c and
 * nowhere else (those caches are per translation unit). oxr_api_session.c
 * consults it through here, so the begin-time floor and the request denial are
 * governed by one latched answer and can never disagree within a process.
 *
 * @public @memberof oxr_session
 */
bool
oxr_session_mode_floor_enabled(void);

/*!
 * #1499: may the runtime move the display out of a mode @p sess cannot fill?
 *
 * Gathers the two carve-outs — the device PINS its mode
 * (XRT_DEVICE_PROPERTY_OUTPUT_MODE_PINNED; a failed query means "not pinned")
 * and service mode, where the panel lease owns the display-global mode — and
 * answers with @ref oxr_may_demote.
 *
 * ONE helper because the begin-time floor and the
 * xrRequestDisplayRenderingModeDXR denial are the same rule pointing in two
 * directions and MUST agree: a pinned session that cannot re-request the mode
 * it is already in, or a service-mode client whose request never reaches the
 * lease holder, is the exact divergence this exists to prevent.
 *
 * @param      sess        The session asking.
 * @param      head        The head device; NULL is treated as "not pinned".
 * @param[out] out_pinned  Optional: did the device report a pin?
 * @param[out] out_service Optional: is this a service-mode session?
 *
 * @public @memberof oxr_session
 */
bool
oxr_session_may_move_display_mode(struct oxr_session *sess,
                                  struct xrt_device *head,
                                  bool *out_pinned,
                                  bool *out_service);

XrResult
oxr_system_enumerate_view_conf_views(struct oxr_logger *log,
                                     struct oxr_system *sys,
                                     XrViewConfigurationType viewConfigurationType,
                                     uint32_t viewCapacityInput,
                                     uint32_t *viewCountOutput,
                                     XrViewConfigurationView *views);

bool
oxr_system_get_hand_tracking_support(struct oxr_logger *log, struct oxr_instance *inst);

bool
oxr_system_get_eye_gaze_support(struct oxr_logger *log, struct oxr_instance *inst);

bool
oxr_system_get_force_feedback_support(struct oxr_logger *log, struct oxr_instance *inst);

void
oxr_system_get_face_tracking_htc_support(struct oxr_logger *log,
                                         struct oxr_instance *inst,
                                         bool *supports_eye,
                                         bool *supports_lip);

void
oxr_system_get_face_tracking2_fb_support(struct oxr_logger *log,
                                         struct oxr_instance *inst,
                                         bool *supports_audio,
                                         bool *supports_visual);

bool
oxr_system_get_body_tracking_fb_support(struct oxr_logger *log, struct oxr_instance *inst);

bool
oxr_system_get_full_body_tracking_meta_support(struct oxr_logger *log, struct oxr_instance *inst);

bool
oxr_system_get_body_tracking_calibration_meta_support(struct oxr_logger *log, struct oxr_instance *inst);

/*
 *
 * oxr_event.cpp
 *
 */

XrResult
oxr_event_push_XrEventDataSessionStateChanged(struct oxr_logger *log,
                                              struct oxr_session *sess,
                                              XrSessionState state,
                                              XrTime time);

XrResult
oxr_event_push_XrEventDataInteractionProfileChanged(struct oxr_logger *log, struct oxr_session *sess);

#ifdef OXR_HAVE_DXR_window_visibility
//! ADR-062 D4: XrEventDataWindowVisibilityChangedDXR (one WARN per event).
XrResult
oxr_event_push_XrEventDataWindowVisibilityChangedDXR(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrBool32 visible,
                                                     XrWindowVisibilityReasonDXR reason,
                                                     XrTime time);
#endif

XrResult
oxr_event_push_XrEventDataReferenceSpaceChangePending(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      XrReferenceSpaceType referenceSpaceType,
                                                      XrTime changeTime,
                                                      XrBool32 poseValid,
                                                      const XrPosef *poseInPreviousSpace);

/*!
 * ADR-066 C1 (XR_DXR_display_info v27): the rendering-mode table changed, the
 * active index did not. Never the answer to a mode request.
 */
XrResult
oxr_event_push_XrEventDataRenderingModeTableChanged(struct oxr_logger *log,
                                                    struct oxr_session *sess,
                                                    uint32_t activeModeIndex,
                                                    uint64_t flags);

XrResult
oxr_event_push_XrEventDataRenderingModeChanged(struct oxr_logger *log,
                                                struct oxr_session *sess,
                                                uint32_t previousModeIndex,
                                                uint32_t currentModeIndex);

XrResult
oxr_event_push_XrEventDataHardwareDisplayStateChanged(struct oxr_logger *log,
                                                       struct oxr_session *sess,
                                                       XrBool32 hardwareDisplay3D);

XrResult
oxr_event_push_XrEventDataDisplayModeRequestDenied(struct oxr_logger *log,
                                                   struct oxr_session *sess,
                                                   uint32_t requestedModeIndex,
                                                   int32_t requestedHardware3D,
                                                   uint32_t reason);

XrResult
oxr_event_push_XrEventDataEyeTrackingStateChanged(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrBool32 isTracking,
                                                  XrEyeTrackingModeDXR activeMode);

/*!
 * Push an `XrEventDataDisplaysChangedDXR` (XR_DXR_display_info v23, display
 * hotplug — ADR-047 Amendment 8): the display list changed and has already
 * been applied.
 */
XrResult
oxr_event_push_XrEventDataDisplaysChangedDXR(struct oxr_logger *log, struct oxr_session *sess, uint32_t displayCount);

#ifdef OXR_HAVE_DXR_depth_budget
/*!
 * Push an `XrEventDataRearDepthBudgetStateChangedDXR` onto the instance event
 * queue. Fired from the locate path when the rear-depth-budget STATE changes -
 * never on ramp progress, which the app reads per-locate from the chained
 * XrRearDepthBudgetDXR.
 */
XrResult
oxr_event_push_XrEventDataRearDepthBudgetStateChanged(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      XrRearDepthBudgetStateDXR previousState,
                                                      XrRearDepthBudgetStateDXR newState);
#endif // OXR_HAVE_DXR_depth_budget

#ifdef OXR_HAVE_DXR_local_3d_zone
/*!
 * Push an `XrEventDataLocal3DZoneViewSizeChangedDXR` onto the instance event
 * queue (#439 Phase 3 Q4). Fired from the frame-end poll when the
 * compositor's recommended per-view render size changes (mask activation /
 * deactivation / window resize); the app should recreate its projection
 * swapchains at the new size. Purely advisory — a laggy app stays correct,
 * just soft.
 */
XrResult
oxr_event_push_XrEventDataLocal3DZoneViewSizeChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     uint32_t recommendedImageRectWidth,
                                                     uint32_t recommendedImageRectHeight);
#endif // OXR_HAVE_DXR_local_3d_zone

#ifdef OXR_HAVE_DXR_workspace_file_dialog
/*!
 * Push an `XrEventDataFilePickerCompleteDXR` onto the instance event queue.
 *
 * Caller passes the originating session (used by `is_session_link_to_event`
 * to route the event back to the requester on xrPollEvent), the
 * monotonic request ID the runtime returned from `xrRequestFilePickerDXR`,
 * the completion outcome, and the picked path (UTF-8, NUL-terminated).
 *
 * `path` may be NULL or empty for non-SUCCESS outcomes; in those cases
 * the embedded buffer is zero-filled.
 */
XrResult
oxr_event_push_XrEventDataFilePickerComplete(struct oxr_logger *log,
                                              struct oxr_session *sess,
                                              XrAsyncRequestIdDXR requestId,
                                              XrFilePickerResultDXR result,
                                              const char *path);
#endif // OXR_HAVE_DXR_workspace_file_dialog

#ifdef OXR_HAVE_DXR_mcp_tools
/*!
 * Push an `XrEventDataMCPToolCallDXR` onto the instance event queue.
 *
 * Called by the MCP app-tool trampoline (oxr_mcp_app_tools.c) when an
 * agent invokes an app-registered tool; the app fetches the args via
 * `xrGetMCPToolCallArgsDXR(callId)` and answers with
 * `xrSubmitMCPToolResultDXR`.
 */
XrResult
oxr_event_push_XrEventDataMCPToolCall(struct oxr_logger *log,
                                      struct oxr_session *sess,
                                      uint64_t call_id,
                                      const char *tool_name,
                                      uint32_t args_size);

/*!
 * Unregister every app tool the session registered via
 * `xrRegisterMCPToolDXR` and fail its pending tool calls. Called from
 * session destroy. Implemented in oxr_mcp_app_tools.c.
 */
void
oxr_mcp_app_tools_session_destroy(struct oxr_session *sess);
#endif // OXR_HAVE_DXR_mcp_tools

#ifdef OXR_HAVE_DXR_android_surface_binding
/*!
 * @name XR_DXR_android_surface_binding internals (oxr_android_surface.c)
 * @{
 */

/*!
 * Publish (or, with a NULL/empty binding, drop) the app-provided Android
 * Surface. Takes the runtime's OWN `ANativeWindow_acquire()` reference,
 * releases the one the previous publish left on @p sess, and pushes the window
 * into `android_globals` — the channel the vk_native compositor target already
 * polls per frame to (re)build its VkSurfaceKHR (#507/#528).
 *
 * @p sess may be NULL during xrCreateSession, before the session object owns
 * anything; @p out_window then receives the referenced window so the caller can
 * hand it to the compositor and adopt the reference itself.
 */
XrResult
oxr_android_surface_publish(struct oxr_logger *log,
                            struct oxr_session *sess,
                            const XrAndroidSurfaceBindingCreateInfoDXR *binding,
                            void **out_window);

/*!
 * Release the session's outstanding ANativeWindow reference. Session destroy.
 */
void
oxr_android_surface_session_fini(struct oxr_session *sess);

/*!
 * Evaluate the OEM container-scaled tell against a freshly published window
 * rect and, when the answer changes, emit
 * `XrEventDataAndroidWindowLayoutHintDXR` (#1396).
 *
 * The runtime owns the POLICY (the vendor scale probe and the exact-integer
 * search, shared verbatim with the hosted `MonadoView` path through
 * `MiniWindowLayout`); the app owns its WINDOW and applies the answer. An app
 * that ignores the event keeps the honest 2D fallback.
 */
void
oxr_android_window_hint_update(struct oxr_logger *log,
                               struct oxr_session *sess,
                               int32_t x,
                               int32_t y,
                               uint32_t w,
                               uint32_t h,
                               uint32_t disp_w,
                               uint32_t disp_h);

/*!
 * Re-emit the active layout hint, if any — `xrBeginSession` and every surface
 * republish, so an app that starts or resumes already inside a scaled
 * container never misses it.
 */
void
oxr_android_window_hint_reemit(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Deliver a hint that was coalesced during a burst of recomputes (#1401).
 *
 * Called from the frame loop, so the answer a drag-resize gesture settled on
 * still reaches the app once the gesture goes quiet — coalescing must never be
 * able to DROP the last answer, only delay it. A no-op (two loads and a
 * compare) whenever nothing is pending, which is always on a device whose
 * scaled container is a fixed placement.
 */
void
oxr_android_window_hint_flush(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Push an `XrEventDataAndroidWindowLayoutHintDXR` onto the instance event
 * queue. @p active false zeroes every other field (restore the layout).
 *
 * @p repeat marks a recompute INSIDE an episode rather than a container
 * transition: same event, but logged at INFO so a resizable container cannot
 * turn the WARN tier into a gesture trace (#1401).
 */
XrResult
oxr_event_push_XrEventDataAndroidWindowLayoutHint(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrBool32 active,
                                                  float scale,
                                                  int32_t layout_w,
                                                  int32_t layout_h,
                                                  int32_t buffer_w,
                                                  int32_t buffer_h,
                                                  int32_t phys_x,
                                                  int32_t phys_y,
                                                  bool repeat);

/*! @} */
#endif // OXR_HAVE_DXR_android_surface_binding

#ifdef OXR_HAVE_FB_display_refresh_rate
XrResult
oxr_event_push_XrEventDataDisplayRefreshRateChangedFB(struct oxr_logger *log,
                                                      struct oxr_session *sess,
                                                      float fromDisplayRefreshRate,
                                                      float toDisplayRefreshRate);
#endif // OXR_HAVE_FB_display_refresh_rate

#ifdef OXR_HAVE_EXTX_overlay
XrResult
oxr_event_push_XrEventDataMainSessionVisibilityChangedEXTX(struct oxr_logger *log,
                                                           struct oxr_session *sess,
                                                           bool visible);
#endif // OXR_HAVE_EXTX_overlay

#ifdef OXR_HAVE_EXT_performance_settings
XrResult
oxr_event_push_XrEventDataPerfSettingsEXTX(struct oxr_logger *log,
                                           struct oxr_session *sess,
                                           enum xrt_perf_domain domain,
                                           enum xrt_perf_sub_domain subDomain,
                                           enum xrt_perf_notify_level fromLevel,
                                           enum xrt_perf_notify_level toLevel);
#endif // OXR_HAVE_EXT_performance_settings
/*!
 * This clears all pending events refers to the given session.
 */
XrResult
oxr_event_remove_session_events(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Will return one event if available, also drain the sessions event queues.
 */
XrResult
oxr_poll_event(struct oxr_logger *log, struct oxr_instance *inst, XrEventDataBuffer *eventData);


/*
 *
 * oxr_xdev.c
 *
 */

void
oxr_xdev_destroy(struct xrt_device **xdev_ptr);

/*!
 * Return true if it finds an input of that name on this device.
 */
bool
oxr_xdev_find_input(struct xrt_device *xdev, enum xrt_input_name name, struct xrt_input **out_input);

/*!
 * Return true if it finds an output of that name on this device.
 */
bool
oxr_xdev_find_output(struct xrt_device *xdev, enum xrt_output_name name, struct xrt_output **out_output);

#ifdef OXR_HAVE_MNDX_xdev_space
static inline XrXDevListMNDX
oxr_xdev_list_to_openxr(struct oxr_xdev_list *sc)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrXDevListMNDX, sc);
}

XrResult
oxr_xdev_list_create(struct oxr_logger *log,
                     struct oxr_session *sess,
                     const XrCreateXDevListInfoMNDX *createInfo,
                     struct oxr_xdev_list **out_xdl);

XrResult
oxr_xdev_list_get_properties(struct oxr_logger *log,
                             struct oxr_xdev_list *xdl,
                             uint32_t index,
                             XrXDevPropertiesMNDX *properties);

XrResult
oxr_xdev_list_space_create(struct oxr_logger *log,
                           struct oxr_xdev_list *xdl,
                           const XrCreateXDevSpaceInfoMNDX *createInfo,
                           uint32_t index,
                           struct oxr_space **out_space);

#endif // OXR_HAVE_MNDX_xdev_space


/*
 *
 * OpenGL, located in various files.
 *
 */

#ifdef XR_USE_GRAPHICS_API_OPENGL
#ifdef XR_USE_PLATFORM_XLIB

XrResult
oxr_session_populate_gl_xlib(struct oxr_logger *log,
                             struct oxr_system *sys,
                             XrGraphicsBindingOpenGLXlibKHR const *next,
                             struct oxr_session *sess);
#endif // XR_USE_PLATFORM_XLIB

#ifdef XR_USE_PLATFORM_WIN32
XrResult
oxr_session_populate_gl_win32(struct oxr_logger *log,
                              struct oxr_system *sys,
                              XrGraphicsBindingOpenGLWin32KHR const *next,
                              struct oxr_session *sess);
#endif // XR_USE_PLATFORM_WIN32
#endif // XR_USE_GRAPHICS_API_OPENGL

#if defined(XR_USE_GRAPHICS_API_OPENGL) || defined(XR_USE_GRAPHICS_API_OPENGL_ES)
XrResult
oxr_swapchain_gl_create(struct oxr_logger * /*log*/,
                        struct oxr_session *sess,
                        const XrSwapchainCreateInfo * /*createInfo*/,
                        struct oxr_swapchain **out_swapchain);

#endif // XR_USE_GRAPHICS_API_OPENGL || XR_USE_GRAPHICS_API_OPENGL_ES

/*!
 * Check if GL native compositor should be used.
 * Returns true if the GL native compositor is built and enabled.
 */
bool
oxr_gl_native_compositor_supported(struct oxr_system *sys);

#ifdef XRT_HAVE_GL_NATIVE_COMPOSITOR
/*!
 * Populate the session with the GL native compositor.
 * This bypasses Vulkan entirely for OpenGL apps.
 */
XrResult
oxr_session_populate_gl_native(struct oxr_logger *log,
                                struct oxr_system *sys,
                                void *window_handle,
                                void *gl_context,
                                void *gl_display,
                                void *shared_texture_handle,
                                bool transparent_background,
                                uint64_t bound_display_id,
                                const void *texture_target_binding,
                                struct oxr_session *sess);
#endif

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XRT_HAVE_OPENGL)
/*!
 * Populate the session for macOS OpenGL via Metal native compositor + IOSurface.
 */
XrResult
oxr_session_populate_gl_macos(struct oxr_logger *log,
                               struct oxr_system *sys,
                               const void *next,
                               void *window_handle,
                               void *shared_iosurface,
                               bool transparent_background,
                               uint64_t bound_display_id,
                               struct oxr_session *sess);
#endif

#if defined(XR_USE_GRAPHICS_API_OPENGL_ES)
#if defined(XR_USE_PLATFORM_ANDROID)
XrResult
oxr_session_populate_gles_android(struct oxr_logger *log,
                                  struct oxr_system *sys,
                                  XrGraphicsBindingOpenGLESAndroidKHR const *next,
                                  struct oxr_session *sess);
#endif // XR_USE_PLATFORM_ANDROID
#endif // XR_USE_GRAPHICS_API_OPENGL_ES


/*
 *
 * Vulkan, located in various files.
 *
 */

#ifdef XR_USE_GRAPHICS_API_VULKAN

XrResult
oxr_vk_get_instance_exts(struct oxr_logger *log,
                         struct oxr_system *sys,
                         uint32_t namesCapacityInput,
                         uint32_t *namesCountOutput,
                         char *namesString);

XrResult
oxr_vk_get_device_exts(struct oxr_logger *log,
                       struct oxr_system *sys,
                       uint32_t namesCapacityInput,
                       uint32_t *namesCountOutput,
                       char *namesString);

XrResult
oxr_vk_get_requirements(struct oxr_logger *log,
                        struct oxr_system *sys,
                        XrGraphicsRequirementsVulkanKHR *graphicsRequirements);

XrResult
oxr_vk_create_vulkan_instance(struct oxr_logger *log,
                              struct oxr_system *sys,
                              const XrVulkanInstanceCreateInfoKHR *createInfo,
                              VkInstance *vulkanInstance,
                              VkResult *vulkanResult);

XrResult
oxr_vk_create_vulkan_device(struct oxr_logger *log,
                            struct oxr_system *sys,
                            const XrVulkanDeviceCreateInfoKHR *createInfo,
                            VkDevice *vulkanDevice,
                            VkResult *vulkanResult);

XrResult
oxr_vk_get_physical_device(struct oxr_logger *log,
                           struct oxr_instance *inst,
                           struct oxr_system *sys,
                           VkInstance vkInstance,
                           PFN_vkGetInstanceProcAddr getProc,
                           VkPhysicalDevice *vkPhysicalDevice);

XrResult
oxr_session_populate_vk(struct oxr_logger *log,
                        struct oxr_system *sys,
                        XrGraphicsBindingVulkanKHR const *next,
                        struct oxr_session *sess);

XrResult
oxr_swapchain_vk_create(struct oxr_logger * /*log*/,
                        struct oxr_session *sess,
                        const XrSwapchainCreateInfo * /*createInfo*/,
                        struct oxr_swapchain **out_swapchain);

/*!
 * Check if VK native compositor should be used (Windows only).
 */
bool
oxr_vk_native_compositor_supported(struct oxr_system *sys, void *window_handle);

#ifdef XRT_HAVE_VK_NATIVE_COMPOSITOR
/*!
 * Populate the session with the VK native compositor.
 * This uses direct Vulkan rendering without the multi-compositor.
 */
XrResult
oxr_session_populate_vk_native(struct oxr_logger *log,
                                struct oxr_system *sys,
                                XrGraphicsBindingVulkanKHR const *next,
                                void *window_handle,
                                bool window_is_wayland,
                                void *shared_texture_handle,
                                bool transparent_background,
                                uint64_t bound_display_id,
                                const void *texture_target_binding,
                                struct oxr_session *sess);
#endif

#endif


/*
 *
 * EGL, located in various files.
 *
 */

#ifdef XR_USE_PLATFORM_EGL

XrResult
oxr_session_populate_egl(struct oxr_logger *log,
                         struct oxr_system *sys,
                         XrGraphicsBindingEGLMNDX const *next,
                         struct oxr_session *sess);

#endif

/*
 *
 * D3D version independent routines, located in oxr_d3d.cpp
 *
 */

#if defined(XRT_HAVE_D3D11) || defined(XRT_HAVE_D3D12) || defined(XRT_DOXYGEN)
/// Common GetRequirements call for D3D11 and D3D12
XrResult
oxr_d3d_get_requirements(struct oxr_logger *log,
                         struct oxr_system *sys,
                         LUID *adapter_luid,
                         D3D_FEATURE_LEVEL *min_feature_level);

/// Verify the provided LUID matches the expected one in @p sys
XrResult
oxr_d3d_check_luid(struct oxr_logger *log, struct oxr_system *sys, LUID *adapter_luid);
#endif

/*
 *
 * D3D11, located in various files.
 *
 */

#ifdef XR_USE_GRAPHICS_API_D3D11

XrResult
oxr_d3d11_get_requirements(struct oxr_logger *log,
                           struct oxr_system *sys,
                           XrGraphicsRequirementsD3D11KHR *graphicsRequirements);

/**
 * @brief Check to ensure the device provided at session create matches the LUID we returned earlier.
 *
 * @return XR_SUCCESS if the device matches the LUID
 */
XrResult
oxr_d3d11_check_device(struct oxr_logger *log, struct oxr_system *sys, ID3D11Device *device);


XrResult
oxr_session_populate_d3d11(struct oxr_logger *log,
                           struct oxr_system *sys,
                           XrGraphicsBindingD3D11KHR const *next,
                           struct oxr_session *sess);

XrResult
oxr_swapchain_d3d11_create(struct oxr_logger *,
                           struct oxr_session *sess,
                           const XrSwapchainCreateInfo *,
                           struct oxr_swapchain **out_swapchain);

/*!
 * Check if D3D11 native compositor should be used.
 * Returns true if we have a window handle and D3D11 native compositor is built.
 */
bool
oxr_d3d11_native_compositor_supported(struct oxr_system *sys, void *window_handle);

#ifdef XRT_HAVE_D3D11_NATIVE_COMPOSITOR
/*!
 * Populate the session with the D3D11 native compositor.
 * This bypasses Vulkan entirely for D3D11 apps.
 */
XrResult
oxr_session_populate_d3d11_native(struct oxr_logger *log,
                                   struct oxr_system *sys,
                                   XrGraphicsBindingD3D11KHR const *next,
                                   void *window_handle,
                                   void *shared_texture_handle,
                                   bool transparent_background,
                                   uint64_t bound_display_id,
                                   const void *texture_target_binding,
                                   struct oxr_session *sess);
#endif

#endif

#ifdef XR_USE_GRAPHICS_API_D3D12

/*!
 * Check if D3D12 native compositor should be used.
 */
bool
oxr_d3d12_native_compositor_supported(struct oxr_system *sys, void *window_handle);

#ifdef XRT_HAVE_D3D12_NATIVE_COMPOSITOR
/*!
 * Populate the session with the D3D12 native compositor.
 * This bypasses Vulkan entirely for D3D12 apps.
 */
XrResult
oxr_session_populate_d3d12_native(struct oxr_logger *log,
                                   struct oxr_system *sys,
                                   XrGraphicsBindingD3D12KHR const *next,
                                   void *window_handle,
                                   void *shared_texture_handle,
                                   bool transparent_background,
                                   uint64_t bound_display_id,
                                   const void *texture_target_binding,
                                   struct oxr_session *sess);
#endif

#endif

/*
 *
 * Metal, located in various files.
 *
 */

#if defined(XR_USE_GRAPHICS_API_METAL) || defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR)

/*!
 * Check if Metal native compositor should be used.
 * Declared under both XR_USE_GRAPHICS_API_METAL and XRT_HAVE_METAL_NATIVE_COMPOSITOR
 * so Vulkan session code can also check for Metal native support.
 */
bool
oxr_metal_native_compositor_supported(struct oxr_system *sys, void *window_handle);

#ifdef XRT_HAVE_METAL_NATIVE_COMPOSITOR
/*!
 * Populate the session with the Metal native compositor.
 * This bypasses Vulkan entirely for Metal apps.
 *
 * @param offscreen  True when the Cocoa window binding was provided with
 *                   viewHandle=NULL, signalling the app wants offscreen /
 *                   shared-texture mode (no visible compositor window).
 */
XrResult
oxr_session_populate_metal_native(struct oxr_logger *log,
                                  struct oxr_system *sys,
                                  XrGraphicsBindingMetalKHR const *next,
                                  void *window_handle,
                                  bool offscreen,
                                  void *shared_texture_handle,
                                  bool transparent_background,
                                  uint64_t bound_display_id,
                                  struct oxr_session *sess);

/*!
 * ADR-050: hand the bound window's drag + resize to the Metal compositor
 * (runtime-owned, phase-snapped, atomic), unless @p app_owned or the session
 * is not eligible (offscreen / shared texture / workspace / sub-view binding,
 * DXR_MACOS_NATIVE_DRAG=1).
 */
void
oxr_session_metal_native_setup_window_placement(struct oxr_session *sess, bool app_owned);
#endif

#if defined(XRT_HAVE_METAL_NATIVE_COMPOSITOR) && defined(XR_USE_GRAPHICS_API_VULKAN)
/*!
 * Populate a Vulkan session using the Metal native compositor for presentation.
 * The Metal compositor handles windowing and display; comp_vk_client bridges
 * Vulkan swapchains to Metal textures via VK_EXT_external_memory_metal.
 */
XrResult
oxr_session_populate_vk_with_metal_native(struct oxr_logger *log,
                                           struct oxr_system *sys,
                                           XrGraphicsBindingVulkanKHR const *next,
                                           void *window_handle,
                                           void *shared_iosurface,
                                           bool transparent_background,
                                           struct oxr_session *sess);

/*!
 * macOS: should this Vulkan session be presented by the Metal native
 * compositor instead of vk_native? True when ANY registered display plug-in
 * offers a Metal factory but no Vulkan one, whether or not it claimed a display
 * at start (a Metal-only vendor plug-in such as Leia SR on macOS: its panel may
 * be hot-plugged later and only comp_metal segments on macOS), or when the
 * active display processor is Metal-only. DXR_MACOS_VK_VIA_METAL=1|0 forces
 * either way. Logs the
 * decision once (WARN). False off macOS / without both compositors.
 */
bool
oxr_vk_route_via_metal(struct oxr_system *sys);
#endif

#endif

/*
 *
 * D3D12, located in various files.
 *
 */

#ifdef XR_USE_GRAPHICS_API_D3D12

XrResult
oxr_d3d12_get_requirements(struct oxr_logger *log,
                           struct oxr_system *sys,
                           XrGraphicsRequirementsD3D12KHR *graphicsRequirements);

/**
 * @brief Check to ensure the device provided at session create matches the LUID we returned earlier.
 *
 * @return XR_SUCCESS if the device matches the LUID
 */
XrResult
oxr_d3d12_check_device(struct oxr_logger *log, struct oxr_system *sys, ID3D12Device *device);


XrResult
oxr_session_populate_d3d12(struct oxr_logger *log,
                           struct oxr_system *sys,
                           XrGraphicsBindingD3D12KHR const *next,
                           struct oxr_session *sess);

XrResult
oxr_swapchain_d3d12_create(struct oxr_logger *,
                           struct oxr_session *sess,
                           const XrSwapchainCreateInfo *,
                           struct oxr_swapchain **out_swapchain);

#endif

/*
 *
 * Structs
 *
 */


/*!
 * Used to hold diverse child handles and ensure orderly destruction.
 *
 * Each object referenced by an OpenXR handle should have one of these as its
 * first element, thus "extending" this class.
 */
struct oxr_handle_base
{
	//! Magic (per-handle-type) value for debugging.
	uint64_t debug;

	/*!
	 * Pointer to this object's parent handle holder, if any.
	 */
	struct oxr_handle_base *parent;

	/*!
	 * Array of children, if any.
	 */
	struct oxr_handle_base *children[XRT_MAX_HANDLE_CHILDREN];

	/*!
	 * Guards @ref children: a slot is claimed (oxr_handle_init) and released
	 * (oxr_handle_destroy) under it. Two threads creating handles under one
	 * parent used to race for the same free slot, so one child was never
	 * recorded and its later destroy failed with XR_ERROR_RUNTIME_FAILURE
	 * ("Parent handle does not refer to this handle") - the CTS
	 * multithreading test creates action sets from several threads.
	 */
	struct os_mutex children_mutex;

	/*!
	 * Current handle state.
	 */
	enum oxr_handle_state state;

	/*!
	 * Destroy the object this handle refers to.
	 */
	oxr_handle_destroyer destroy;
};

/*!
 * Single or multiple devices grouped together to form a system that sessions
 * can be created from. Might need to open devices to get all
 * properties from it, but shouldn't.
 *
 * Not strictly an object, but an atom.
 *
 * Valid only within an XrInstance (@ref oxr_instance)
 *
 * @obj{XrSystemId}
 */
struct oxr_system
{
	struct oxr_instance *inst;

	//! The @ref xrt_iface level system.
	struct xrt_system *xsys;

	//! System devices used in all session types.
	struct xrt_system_devices *xsysd;

	//! Space overseer used in all session types.
	struct xrt_space_overseer *xso;

	//! System compositor, used to create session compositors.
	struct xrt_system_compositor *xsysc;

	XrSystemId systemId;

	//! Have the client application called the gfx api requirements func?
	bool gotten_requirements;

	//! #1041 / #939: the content mode a session was in when xrEndSession
	//! dropped the panel to 2D, so a later xrBeginSession can put it back
	//! instead of coming up flat. Lives on the SYSTEM, not the session: the
	//! drop is written into the shared head device, which outlives the
	//! session, so a NEW session in the same process (plain-Chrome WebXR's XR
	//! utility process opens one XrSession per immersive session) inherited
	//! mode 0 and rendered 2D under a 2D lens until the user toggled twice.
	//! Only meaningful while @ref has_ended_rendering_mode is true; cleared
	//! once consumed.
	uint32_t ended_rendering_mode_index;
	bool has_ended_rendering_mode;

	/*!
	 * #1510: the rendering mode a LEGACY session (no XR_DXR_display_info)
	 * runs in — the "mode floor". A legacy app submits a fixed two views, so
	 * a mode with more tiles than that leaves the remainder at the clear
	 * colour; the floor moves the display to a mode the app can fill BEFORE
	 * it is sized, so the mode, the compromise view scale, the compositor
	 * grid and the display processor all agree.
	 *
	 * Decided once in oxr_system_fill_in() (together with the compromise
	 * scale it implies, so the two can never disagree) and applied by
	 * xrBeginSession. Only meaningful while
	 * `xsysc->info.legacy_app_tile_scaling` is true. The rule itself lives in
	 * @ref oxr_legacy_mode_rule.h.
	 */
	uint32_t legacy_rendering_mode_index;

	//! #1510: true when @ref legacy_rendering_mode_index differs from the mode
	//! the device was in, i.e. the floor has a switch to perform.
	bool legacy_rendering_mode_forced;

	//! #1510: true when the mode the legacy session ends up in STILL has more
	//! views than it can submit — the floor could not be applied because the
	//! device pins its mode (SIM_DISPLAY_FORCE_MODE) or the panel lease owns it
	//! in service mode. xrCreateSession warns; the under-submit clamp stands.
	bool legacy_mode_unfillable;

	/*!
	 * #1486: the primary view configurations this system advertises, in the
	 * order xrEnumerateViewConfigurations reports them - PRIMARY_STEREO
	 * first when present, so a stereo-fixed app that takes entry 0 keeps
	 * exactly today's behaviour.
	 *
	 * @ref view_config_view_counts is the count each TYPE reports
	 * (PRIMARY_MONO 1, PRIMARY_STEREO always 2, PRIMARY_MULTIVIEW_DXR the
	 * device max across rendering modes times XRT_MAX_SEGMENTS — one view set
	 * per window segment, multi-screen M3). It is NOT @ref view_count: that
	 * one stays the DEVICE max and keeps sizing every device-facing call and
	 * the IPC mirror.
	 */
	uint32_t view_config_count;                   //!< 1 or 2.
	XrViewConfigurationType view_config_types[2]; //!< Advertised types.
	uint32_t view_config_view_counts[2];          //!< Views reported per type.
	//! Multi-screen M3: the largest of @ref view_config_view_counts — how many
	//! entries of @ref views (and the #1488 shadow) are filled.
	uint32_t view_config_max_count;
	//! Multi-screen M3: view sets a PRIMARY_MULTIVIEW_DXR session can carry
	//! (oxr_segment_views_set_capacity), computed once at fill-in. 1 = never
	//! split (every platform but desktop Linux with 2+ DP-backed screens).
	uint32_t multiview_set_capacity;

	/*!
	 * #1486: DXR_VIEW_CONFIG_LEGACY=1, latched at @ref oxr_system_fill_in.
	 *
	 * The switch is read once per process (DEBUG_GET_ONCE_BOOL_OPTION), so it
	 * is recorded here rather than re-read: the view-configuration list is not
	 * the only thing it rolls back. xrEndFrame's projection-layer viewCount
	 * rule has to roll back with it, or the runtime would advertise a
	 * PRIMARY_STEREO reporting 4 views and then refuse the 4-view layer the
	 * app dutifully built.
	 */
	bool view_config_legacy;

	uint32_t view_count; //!< Number of views (1=mono, 2=stereo, 4=quad, etc.)
	XrViewConfigurationView views[XRT_MAX_VIEWS];

	//! #1488: XR_EXT_view_configuration_views_change. Shadow copy of @ref
	//! views whose recommendedImageRect{Width,Height} are allowed to move,
	//! plus its own dedicated lock and the spec's 1 Hz doorbell throttle.
	//! @ref views itself is NEVER mutated after oxr_system_fill_in().
	struct oxr_views_change views_change;
	uint32_t blend_mode_count;
	XrEnvironmentBlendMode blend_modes[3];

	XrReferenceSpaceType reference_spaces[6];
	uint32_t reference_space_count;

	//! Cache of the last known system roles, see @ref xrt_system_roles::generation_id
	struct xrt_system_roles dynamic_roles_cache;
	struct os_mutex sync_actions_mutex;

	struct xrt_visibility_mask *visibility_mask[XRT_MAX_VIEWS];

#ifdef OXR_HAVE_MNDX_xdev_space
	bool supports_xdev_space;
#endif

#ifdef XR_USE_GRAPHICS_API_VULKAN
	//! The instance/device we create when vulkan_enable2 is used
	VkInstance vulkan_enable2_instance;
	//! The device returned with the last xrGetVulkanGraphicsDeviceKHR or xrGetVulkanGraphicsDevice2KHR call.
	//! XR_NULL_HANDLE if neither has been called.
	VkPhysicalDevice suggested_vulkan_physical_device;

	/*!
	 * #1539: the VkInstance + loader entry point that came with the call that
	 * set @ref suggested_vulkan_physical_device, so
	 * `xrGetVulkanDeviceExtensionsKHR` can enumerate that physical device's
	 * extensions and drop the optional-if-present Win32 external trio from its
	 * answer when the driver lacks them. `VK_NULL_HANDLE` / `NULL` until
	 * `xrGetVulkanGraphicsDevice[2]KHR` has been called.
	 */
	VkInstance suggested_vulkan_instance;
	PFN_vkGetInstanceProcAddr suggested_vulkan_get_proc;

	/*!
	 * #868: a queue the RUNTIME owns exclusively, for weaving off the app's
	 * frame thread.
	 *
	 * A VkQueue is externally synchronised — the APPLICATION must serialise
	 * access — so the runtime cannot submit from a repaint thread on the queue
	 * the app also submits to. Doing so is undefined behaviour and was measured
	 * as VK_ERROR_DEVICE_LOST plus
	 * "UNASSIGNED-Threading-MultipleThreads-Write" from validation.
	 *
	 * Under vulkan_enable2 the runtime creates the device, so it can request
	 * ONE extra queue on the app's graphics family and keep it for itself.
	 * Set by oxr_vk_create_vulkan_device; -1 when unavailable (family already
	 * saturated, or vulkan_enable1 where the APP created the device and no
	 * spare queue can be conjured). -1 simply means no repaint on VK.
	 */
	int32_t vulkan_runtime_queue_family;
	int32_t vulkan_runtime_queue_index;

	/*!
	 * #886: the runtime itself added VK_LAYER_DXR_queue_lock to the
	 * VkInstanceCreateInfo at xrCreateVulkanInstanceKHR (vulkan_enable2, the
	 * app had not named it, and the injected create succeeded). Lets the
	 * compositor tell the "injected" route from "app-enabled" — the layer
	 * only sees that it was NAMED, not by whom.
	 */
	bool vulkan_queue_lock_injected;

	struct
	{
		// No better place to keep this state.
		bool external_fence_fd_enabled;
		bool external_semaphore_fd_enabled;
		bool timeline_semaphore_enabled;
		bool win32_keyed_mutex_enabled;
		bool debug_utils_enabled;
		bool image_format_list_enabled;
		//! VK_KHR_get_surface_capabilities2 on the enable2 instance (desktop Linux present timing).
		bool surface_caps2_enabled;
		//! presentId2 + presentTiming enabled on the enable2 device, and the instance can query surfaces.
		bool present_timing_enabled;
		//! VK_KHR_calibrated_timestamps enabled on the enable2 device.
		bool calibrated_timestamps_enabled;
	} vk;

#endif

#if defined(XR_USE_GRAPHICS_API_D3D11) || defined(XR_USE_GRAPHICS_API_D3D12)
	LUID suggested_d3d_luid;
	bool suggested_d3d_luid_valid;
#endif
};


/*
 * Device roles helpers.
 */

// static roles
// clang-format off
static inline struct xrt_device *get_role_head(struct oxr_system *sys) {return sys->xsysd->static_roles.head; }
static inline struct xrt_device *get_role_eyes(struct oxr_system *sys) {return sys->xsysd->static_roles.eyes; }
static inline struct xrt_device *get_role_face(struct oxr_system* sys) { return sys->xsysd->static_roles.face; }
static inline struct xrt_device *get_role_body(struct oxr_system* sys) { return sys->xsysd->static_roles.body; }
static inline struct xrt_device *get_role_hand_tracking_unobstructed_left(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.unobstructed.left; }
static inline struct xrt_device *get_role_hand_tracking_unobstructed_right(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.unobstructed.right; }
static inline struct xrt_device *get_role_hand_tracking_conforming_left(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.conforming.left; }
static inline struct xrt_device *get_role_hand_tracking_conforming_right(struct oxr_system* sys) { return sys->xsysd->static_roles.hand_tracking.conforming.right; }

// clang-format on

// dynamic roles
#define MAKE_GET_DYN_ROLES_FN(ROLE)                                                                                    \
	static inline struct xrt_device *get_role_##ROLE(struct oxr_system *sys)                                       \
	{                                                                                                              \
		const bool is_locked = 0 == os_mutex_trylock(&sys->sync_actions_mutex);                                \
		const int32_t xdev_idx = sys->dynamic_roles_cache.ROLE;                                                \
		if (is_locked) {                                                                                       \
			os_mutex_unlock(&sys->sync_actions_mutex);                                                     \
		}                                                                                                      \
		if (xdev_idx < 0 || xdev_idx >= (int32_t)ARRAY_SIZE(sys->xsysd->xdevs))                                \
			return NULL;                                                                                   \
		return sys->xsysd->xdevs[xdev_idx];                                                                    \
	}
MAKE_GET_DYN_ROLES_FN(left)
MAKE_GET_DYN_ROLES_FN(right)
MAKE_GET_DYN_ROLES_FN(gamepad)
#undef MAKE_GET_DYN_ROLES_FN

#define GET_XDEV_BY_ROLE(SYS, ROLE) (get_role_##ROLE((SYS)))


static inline enum xrt_device_name
get_role_profile_head(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_eyes(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_face(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_body(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_hand_tracking_unobstructed_left(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_hand_tracking_unobstructed_right(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}

static inline enum xrt_device_name
get_role_profile_hand_tracking_conforming_left(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}
static inline enum xrt_device_name
get_role_profile_hand_tracking_conforming_right(struct oxr_system *sys)
{
	return XRT_DEVICE_INVALID;
}

#define MAKE_GET_DYN_ROLE_PROFILE_FN(ROLE)                                                                             \
	static inline enum xrt_device_name get_role_profile_##ROLE(struct oxr_system *sys)                             \
	{                                                                                                              \
		const bool is_locked = 0 == os_mutex_trylock(&sys->sync_actions_mutex);                                \
		const enum xrt_device_name profile_name = sys->dynamic_roles_cache.ROLE##_profile;                     \
		if (is_locked) {                                                                                       \
			os_mutex_unlock(&sys->sync_actions_mutex);                                                     \
		}                                                                                                      \
		return profile_name;                                                                                   \
	}
MAKE_GET_DYN_ROLE_PROFILE_FN(left)
MAKE_GET_DYN_ROLE_PROFILE_FN(right)
MAKE_GET_DYN_ROLE_PROFILE_FN(gamepad)
#undef MAKE_GET_DYN_ROLES_FN

#define GET_PROFILE_NAME_BY_ROLE(SYS, ROLE) (get_role_profile_##ROLE((SYS)))

/*
 * Extensions helpers.
 */

#define MAKE_EXT_STATUS(mixed_case, all_caps) bool mixed_case;
/*!
 * Structure tracking which extensions are enabled for a given instance.
 *
 * Names are systematic: the extension name with the XR_ prefix removed.
 */
struct oxr_extension_status
{
	OXR_EXTENSION_SUPPORT_GENERATE(MAKE_EXT_STATUS)
};
#undef MAKE_EXT_STATUS

/*!
 * Main object that ties everything together.
 *
 * No parent type/handle: this is the root handle.
 *
 * @obj{XrInstance}
 * @extends oxr_handle_base
 */
struct oxr_instance
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	struct u_debug_gui *debug_ui;

	struct xrt_instance *xinst;

	//! Enabled extensions
	struct oxr_extension_status extensions;

	//! The OpenXR version requested in the app info. It determines the instance's OpenXR version.
	struct
	{
		//! Stores only major.minor version. Simplifies comparisons for e.g. "at least OpenXR 1.1".
		XrVersion major_minor;
	} openxr_version;

	// Hardcoded single system.
	struct oxr_system system;

	struct time_state *timekeeping;

	struct
	{
		struct u_hashset *name_store;
		struct u_hashset *loc_store;

		/*!
		 * Recursive. Guards the two stores above AND every action set's own
		 * actions.{name,loc}_store: the duplicate-name check and the insert
		 * must be one atomic step, and the erase in the destroy callbacks
		 * must not interleave with a lookup. Recursive because a failed
		 * create tears its half-built handle down (destroy callback -> erase)
		 * while the creating thread still holds the lock.
		 */
		struct os_mutex mutex;
	} action_sets;

	//! Path store, for looking up paths.
	struct u_hashset *path_store;
	//! Mapping from ID to path.
	struct oxr_path **path_array;
	//! Total length of path array.
	size_t path_array_length;
	//! Number of paths in the array (0 is always null).
	size_t path_num;

	// Event queue.
	struct
	{
		struct os_mutex mutex;
		struct oxr_event *last;
		struct oxr_event *next;
	} event;

	//! Interaction profile bindings that have been suggested by the client.
	struct oxr_interaction_profile **profiles;
	size_t profile_count;

	struct oxr_session *sessions;

	//! Guards the @ref sessions linked list. xrCreateSession appends,
	//! xrDestroySession unlinks, and oxr_poll_event walks it — the CTS
	//! multithreading test does all three concurrently, so the walk must not
	//! race a concurrent unlink+free (heap corruption). Held across the
	//! per-session poll, which is non-blocking on this path.
	struct os_mutex sessions_mutex;
	//! One lazy camera-profile lookup per instance; guarded by sessions_mutex.
	bool camera_profile_checked;

	struct
	{

#define SUBACTION_PATH_MEMBER(X) XrPath X;
		OXR_FOR_EACH_SUBACTION_PATH(SUBACTION_PATH_MEMBER)

#undef SUBACTION_PATH_MEMBER
	} path_cache;

	struct
	{
		struct
		{
			struct
			{
				uint32_t major;
				uint32_t minor;
				uint32_t patch;
				const char *name; //< Engine name, not freed.
			} engine;
		} detected;
	} appinfo;

	struct
	{
		//! Unreal has a bug in the VulkanRHI backend.
		bool disable_vulkan_format_depth_stencil;
		//! Unreal 4 has a bug calling xrEndSession; the function should just exit
		bool skip_end_session;

		/*!
		 * Return XR_ERROR_REFERENCE_SPACE_UNSUPPORTED instead of
		 * XR_ERROR_VALIDATION_FAILURE in xrCreateReferenceSpace.
		 */
		bool no_validation_error_in_create_ref_space;

		//! For applications that rely on views being parallel, notably some OpenVR games with OpenComposite.
		bool parallel_views;

		//! For applications that use stage and don't offer recentering.
		bool map_stage_to_local_floor;
	} quirks;

	//! Debug messengers
	struct oxr_debug_messenger *messengers[XRT_MAX_HANDLE_CHILDREN];

	bool lifecycle_verbose;
	bool debug_views;
	bool debug_spaces;
	bool debug_bindings;

	//! True while some session is the active workspace controller (shell). The
	//! "workspace owns the display mode" gate in xrRequestDisplayRenderingModeDXR /
	//! the isRequestable enumeration only applies when a workspace is actually
	//! managing — single-app out-of-process (no controller) lets the lone app
	//! request modes itself. Set/cleared in xrActivate/DeactivateSpatialWorkspaceEXT.
	bool workspace_controller_active;

#ifdef XRT_FEATURE_RENDERDOC
	RENDERDOC_API_1_4_1 *rdoc_api;
#endif

#ifdef XRT_OS_ANDROID
	enum xrt_android_lifecycle_event activity_state;

	/*!
	 * Input focus of the app's current Activity window: 0 not known yet (no
	 * Activity, e.g. a service overlay), 1 focused, -1 not focused. Written on
	 * the UI thread, read by the session poll. In split screen or freeform
	 * every visible Activity is resumed, so this, not activity_state, says
	 * which app the user is in.
	 */
	xrt_atomic_s32_t window_focus;
#endif // XRT_OS_ANDROID
};

/*!
 * Which rig descriptor a session chained via XR_DXR_view_rig (#396 W7).
 */
enum oxr_view_rig_type
{
	OXR_VIEW_RIG_NONE = 0,    //!< nothing chained — default behavior (qwerty/forcing)
	OXR_VIEW_RIG_DISPLAY = 1, //!< XrDisplayRigDXR
	OXR_VIEW_RIG_CAMERA = 2,  //!< XrCameraRigDXR
};

/*!
 * Per-session view-rig state for XR_DXR_view_rig (#396 W7).
 *
 * The rig drives the view math only on locates that chain a descriptor
 * (per-locate, not sticky — non-chained locates keep the default behavior,
 * including the raw-eye transport contract in XrView.pose for external-window
 * apps). This struct holds the last-parsed values and the one-shot warn latch.
 * Values are stored post-clamp and post-boundary-conversion
 * (convergenceDiopters → inv_convergence_distance, verticalFov → half-tan),
 * i.e. exactly the shape the view math consumes.
 */
struct oxr_view_rig_state
{
	enum oxr_view_rig_type type;
	struct xrt_pose pose; //!< display-plane (display rig) or camera (camera rig) pose

	// Display-rig tunables.
	float virtual_display_height;
	float perspective_factor;

	// Camera-rig tunables.
	float inv_convergence_distance;
	float half_tan_vfov;
	float m2v; //!< meters→world scale on the eye (XrCameraRigDXR::metersToVirtual; 0/unset → 1.0)

	// Shared tunables.
	float ipd_factor;
	float parallax_factor;

	//! One-shot WARN latch for out-of-range descriptor clamping.
	bool clamp_warned;

	/*!
	 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the flags of an
	 * XrViewRigFollowDXR chained next to the descriptor on this locate
	 * (0 = absent). Per locate, like every other field here.
	 */
	uint64_t follow_flags;
	//! One-shot WARN latch: XrViewRigFollowDXR chained without a descriptor.
	bool follow_alone_warned;
	//! One-shot WARN latch: the bit is set but the process has no rig to follow.
	bool follow_no_rig_warned;
	//! One-shot WARN latch: the first locate that followed.
	bool follow_logged;
};

/*!
 * Maximum number of distinct input sources the conformance-automation
 * extension (@ref XR_EXT_conformance_automation) can hold synthetic state for
 * at once. The CTS drives only a handful of sources per session; this is a
 * generous bound.
 */
#define OXR_MAX_CONFORMANCE_OVERRIDES 64

/*!
 * Maximum number of top-level user paths (e.g. /user/hand/left) the
 * conformance-automation extension tracks an active/inactive flag for.
 */
#define OXR_MAX_CONFORMANCE_DEVICES 8

/*!
 * One synthetic input value injected via @ref XR_EXT_conformance_automation.
 * Keyed by @ref source_path which equals the suggested-binding path the CTS
 * passes as `inputSourcePath` — the same value stored in
 * @ref oxr_action_input::bound_path, so no reverse path→device mapping is
 * needed.
 *
 * @ingroup oxr_input
 */
struct oxr_conformance_override
{
	bool used;
	XrPath top_level_path; //!< Owning device, e.g. /user/hand/left.
	XrPath source_path;    //!< Matches @ref oxr_action_input::bound_path.

	enum xrt_input_type type;
	union xrt_input_value value;
	int64_t timestamp;

	bool is_pose;                   //!< True for xrSetInputDeviceLocationEXT.
	struct xrt_space_relation pose; //!< Synthetic pose when @ref is_pose.
};

/*!
 * Per-session synthetic-input state for @ref XR_EXT_conformance_automation.
 * Lives inside @ref oxr_session so it is created and freed with the session —
 * the CTS loads and unloads the runtime hundreds of times, so no state may
 * outlive the instance (see ADR notes / legacy-monado teardown race).
 *
 * @ingroup oxr_input
 */
struct oxr_conformance_state
{
	bool inited;
	struct os_mutex mutex; //!< Guards all fields below vs xrSyncActions.

	//! Top-level paths the CTS has marked active via xrSetInputDeviceActiveEXT.
	XrPath active_devices[OXR_MAX_CONFORMANCE_DEVICES];
	size_t active_device_count;

	struct oxr_conformance_override overrides[OXR_MAX_CONFORMANCE_OVERRIDES];
};

#ifdef OXR_HAVE_DXR_weave
/*!
 * XR_DXR_weave: what the caller already holds of one weave window's shared
 * objects, so each crosses once. See oxr_session::weave.
 */
struct oxr_weave_handed_out
{
	bool exported;
	uint32_t last_w;
	uint32_t last_h;
	bool warned_export_miss;
	bool warned_export_recovered;
	//! XR_DXR_cursor_depth v8: the texture-carrier generation last handed
	//! to the service (sent again only when it changes).
	uint64_t cursor_tex_generation_sent;
};
#endif

/*!
 * Object that client program interact with.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * @obj{XrSession}
 * @extends oxr_handle_base
 */
struct oxr_session
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;
	struct oxr_system *sys;

	/*!
	 * #1486: the primary view configuration THIS session was begun with, and
	 * the view count that type reports to the app.
	 *
	 * The system can advertise more than one type (PRIMARY_STEREO plus
	 * PRIMARY_MULTIVIEW_DXR), so "the session's view config" is a per-session
	 * fact, not a per-system one. Seeded at xrCreateSession from the system's
	 * FIRST advertised type so the fields are sane before xrBeginSession, and
	 * overwritten there once the app has chosen.
	 */
	XrViewConfigurationType view_config_type;
	uint32_t view_config_view_count;

	/*!
	 * ADR-041: has this session already been told its projection submission
	 * uses the deprecated PRIMARY_STEREO 1-view arm? The warning names the
	 * fix, so it is worth exactly once per session and would be ruinous per
	 * frame (this is the xrEndFrame hot path).
	 */
	bool warned_under_submit_deprecated;

	//! What graphics type was this session created with.
	enum oxr_session_graphics_ext gfx_ext;

	//! The @ref xrt_session backing this session.
	struct xrt_session *xs;

	//! Native compositor that is wrapped by client compositors.
	struct xrt_compositor_native *xcn;

	struct xrt_compositor *compositor;

	//! True if using D3D11 native compositor (not multi_compositor).
	bool is_d3d11_native_compositor;

	//! True if using Metal native compositor (not multi_compositor).
	//! Also true for a Vulkan app routed through comp_metal (see
	//! is_vk_via_metal): the flag names the compositor behind xcn.
	bool is_metal_native_compositor;

	/*!
	 * A Vulkan app presented by the Metal native compositor (macOS):
	 * sess->xcn is comp_metal, sess->compositor its comp_vk_client wrapper.
	 * Implies is_metal_native_compositor. Every compositor dispatch keys on
	 * is_metal_native_compositor; this flag is read where a SWAPCHAIN is
	 * handed to comp_metal outside the layer path (the app's are
	 * client_vk_swapchain wrappers, see oxr_session_cursor_draw_hand_request,
	 * #1948) and for diagnostics.
	 */
	bool is_vk_via_metal;

	//! True if using D3D12 native compositor (not multi_compositor).
	bool is_d3d12_native_compositor;

	//! True if using VK native compositor (not multi_compositor).
	bool is_vk_native_compositor;

	//! True if using GL native compositor (not multi_compositor).
	bool is_gl_native_compositor;

	/*!
	 * An IN-PROCESS session's service link (ADR-049 + Amendment 1, ADR-061
	 * decision 16): ONE sessionless service connection carrying its lift
	 * calls and, when sharing is on, its share capability. Created on the
	 * first lift call or at xrBeginSession (sharing), whichever comes first;
	 * freed after the session's lift streams (its children). NULL on IPC
	 * sessions, whose lift calls ride the session's own connection.
	 */
	struct ipc_client_service_link *service_link;

	/*!
	 * ADR-061 spec §5: the app chained XrSessionShareabilityDXR shareable =
	 * XR_FALSE. Travels in the service link's registration for an in-process
	 * session (an IPC session sends it at session create).
	 */
	bool app_share_opt_out;
	//! ADR-061 arm 2: the session installed its service link as the process's share sink.
	bool share_sink_installed;

	/*!
	 * XR_DXR_lift: the conversion module's maxViews as the last successful
	 * xrGetLiftPropertiesDXR read it (0 = not read yet / not reported). Bounds
	 * NVIEW viewCount at submit (#2005 G2, oxr_lift_rules.h).
	 */
	uint32_t lift_max_views;

#ifndef XRT_OS_WINDOWS
	/*!
	 * XR_DXR_lift spec 4, ADR-053 P5 step E: the GPU image kinds (1 << kind)
	 * the service's transport reported for this session's tasks at the last
	 * xrEnumerateLiftTasksDXR (the union over tasks; CPU is not tracked). A
	 * POSIX session offers a GPU kind only once the service took it: the
	 * handshake Windows does per enumeration, remembered for submit / create.
	 */
	uint64_t lift_service_in_kinds;
	uint64_t lift_service_export_kinds;
#endif

	/*!
	 * XR_DXR_lift spec 4 (#2054): the session made a spec-4 call, so it is
	 * opted into the task / provider events (a spec-3 app never receives an
	 * event type it does not know). Set once, never cleared.
	 */
	bool lift_v4;
	//! Last time xrPollEvent drained this session's conversion events (ns).
	uint64_t lift_ev_poll_ns;

	//! True if session was created with an external window handle (XR_DXR_win32_window_binding).
	bool has_external_window;

	//! True once this session set XRT_DEVICE_PROPERTY_EXT_APP_MODE on the shared
	//! head device; oxr_session_destroy then writes it back to 0 (#2619).
	bool ext_app_mode_set;

	//! XR_DXR_win32_window_binding v9 (ADR-060): the session was created with an
	//! XrWin32TextureTargetBindingDXR honoured by its compositor (native D3D11 / D3D12 / Vulkan / GL).
	bool texture_target_bound;

	/*!
	 * XrSessionDisplayBindingDXR (XR_DXR_display_info v22, multi-screen M1):
	 * the display the app pinned the session to; 0 = runtime decides.
	 */
	uint64_t bound_display_id;

	/*!
	 * Display hotplug (ADR-047 Amendment 8): the display-topology generation
	 * (`xrt_instance::get_display_generation`) whose screens this session last
	 * handed its compositor. A frame that sees another re-pushes them.
	 */
	uint64_t display_generation;

	/*!
	 * #2305: the screen the session's own DP was made for (the system default
	 * of its first screen list). Every hotplug re-push to a D3D11 / D3D12 /
	 * GL / Vulkan compositor keeps SYSTEM_DEFAULT on it (u_screen_home_anchor),
	 * so a bound weaver is never re-targeted or doubled by a re-push.
	 */
	struct u_screen_home display_home;
	//! The last anchor outcome logged (one WARN per change, not per re-push).
	int display_home_logged;
	//! The screen list last handed to the compositor (heap; NULL before the
	//! first push). A re-push while the home panel is unplugged keeps it for
	//! a bounded wait (u_screen_home_keep_decide).
	struct xrt_screen_list *display_last_pushed;
	//! The compositor is being left on @ref display_last_pushed since
	//! @ref display_keep_since_ns (os_monotonic_get_ns): the home panel is
	//! unplugged. Checked once per frame against U_SCREEN_HOME_KEEP_BOUND_NS.
	bool display_keeping;
	uint64_t display_keep_since_ns;
	//! The last list handed to the compositor had the home panel unplugged
	//! (u_screen_home_away_next): the session DP may be the DP of the screen
	//! the window was handed to, so its eyes count only under the segment
	//! rule (oxr_segment_views_session_eyes_usable).
	bool display_home_away;

	/*!
	 * #2305: the panel's desktop origin as the resolver published it with the
	 * session's first screen list (start) and with the latest hotplug re-push
	 * (now), panel-confirmed rects only. A DP that cached its origin at
	 * creation keeps reporting the start one after a live arrangement change;
	 * oxr_session_get_window_metrics rebases on the latest
	 * (u_canvas_rebase_display_origin). Not for Metal (its own coordinates).
	 * Written on the frame thread by oxr_session_push_screens.
	 */
	bool panel_origin_valid;
	int32_t panel_origin_start_left;
	int32_t panel_origin_start_top;
	int32_t panel_origin_now_left;
	int32_t panel_origin_now_top;

	/*!
	 * True when the session is bound to a display OTHER than the system
	 * default and that display's size is known: @ref bound_display_info then
	 * backs the session's display-scoped Kooima inputs (physical size,
	 * nominal viewer). Which DP weaves is unchanged in M1.
	 */
	bool bound_display_overrides;
	struct xrt_screen_info bound_display_info;

	/*!
	 * Multi-screen M3 (ADR-047 D3): which views of the app's last
	 * xrLocateViews belong to which window segment. count 0 = one view set
	 * for the whole window. Handed to the compositor with the next frame
	 * (xrEndFrame), whose projection layer carries those views.
	 */
	struct xrt_segment_view_routing seg_route;
	//! Last per-segment view layout logged (one INFO line per change).
	struct xrt_segment_view_routing seg_route_logged;
	//! One-shot WARN: a spanning multiview window whose app cannot take per-segment view sets.
	bool warned_split_needs_activity;
	/*!
	 * The app has chained XrViewActivityStateDXR or XrViewDisplayBindingsDXR
	 * on an xrLocateViews: it can take per-segment view sets, for the rest of
	 * the session (oxr_segment_views_aware_latch).
	 */
	bool segment_views_aware;
	/*!
	 * The split decision of the app's last xrLocateViews (true: per-segment
	 * view sets were allowed). The runtime's own locate
	 * (oxr_session_frame_view_cameras, which chains nothing) takes this
	 * instead of deciding from its own chain, so the frame's cameras are the
	 * views the app was handed.
	 */
	bool app_locate_can_split;
	//! The locate in progress is the runtime's own (oxr_session_frame_view_cameras), not the app's.
	bool locate_internal;
	/*!
	 * Multi-screen over IPC (ADR-047 Amendment 3): this service session asked
	 * the service to segment its window (compositor_segments_enable), so its
	 * locates fetch the service's segment table and its frames send the
	 * routing — only on a box whose service can segment at all.
	 */
	bool seg_ipc;
	//! The routing last sent to the service (it is sent change-only).
	struct xrt_segment_view_routing seg_route_sent;

#ifdef XRT_OS_ANDROID
	//! The last ANativeWindow this session published into `android_globals`
	//! from XR_DXR_android_surface_binding (#1037). A MARKER, not an owned
	//! reference: `android_globals_set_window` adopts the publisher's
	//! reference and is the single owner (#1040). It tells session destroy to
	//! take the window back out of the globals. NULL when the app chained no
	//! binding (the runtime-spawned `_hosted` SurfaceView owns its own
	//! window instead).
	void *android_bound_window;

	/*
	 * #1396 mini-window layout hint (XR_DXR_android_surface_binding spec v2).
	 * The state the runtime keeps so it emits ONE event per distinct answer
	 * and can re-emit it to a late joiner. Plain ints so this block needs no
	 * extension header.
	 *
	 * `android_hint_active` latches: once the app has applied the hint it
	 * publishes the PHYSICAL rect, which fits the panel and therefore no
	 * longer trips the container-scaled tell. A published extent equal to
	 * `android_hint_buffer_*` is what tells "the hint is applied" apart from
	 * "the window left its container".
	 */
	bool android_hint_active;
	bool android_hint_unknown_logged;
	bool android_hint_ignored_logged;
	int32_t android_hint_layout_w, android_hint_layout_h;
	int32_t android_hint_buffer_w, android_hint_buffer_h;
	int32_t android_hint_x, android_hint_y;
	//! Panel extent the hint was computed in. A rotation mid-episode changes
	//! the frame the whole answer lives in, so it ends the episode (#1396).
	int32_t android_hint_disp_w, android_hint_disp_h;
	/*
	 * The layout size of the episode that just ENDED. A hint must never be
	 * derived from a rect that is still the previous hint's layout — that is a
	 * hint computed from a hint (#1396).
	 *
	 * BOUNDED, and that bound is load-bearing: the refusal only has to outlive
	 * the app's asynchronous restore (measured at 50-160 ms), whereas on a
	 * device whose container scale rationalises to a small q the previous
	 * layout EQUALS the container's natural logical size, and an unbounded memo
	 * would refuse every re-entry for the life of the process.
	 */
	int32_t android_hint_prev_layout_w, android_hint_prev_layout_h;
	//! Panel extent the memo was armed against; a different one expires it.
	int32_t android_hint_prev_disp_w, android_hint_prev_disp_h;
	//! Monotonic ns at arming; @ref OXR_ANDROID_PREV_LAYOUT_GRACE_NS expires it.
	uint64_t android_hint_prev_armed_ns;
	bool android_hint_prev_refused_logged;
	float android_hint_scale;
	/*
	 * #1401 — coalescing of RECOMPUTES INSIDE one episode.
	 *
	 * Each distinct answer costs the app a buffer resize, so a container the
	 * user can DRAG-RESIZE would produce one event (and one WARN) per
	 * intermediate size mid-gesture. Not reachable on the NP02J — its
	 * mini-window is a fixed nominal placement — but it was seen in miniature
	 * during a rotation before the prev-layout guard landed (three ON events in
	 * 66 ms as the numbers chased each other). So: the FIRST answer of an
	 * episode is always emitted immediately (it is the container transition,
	 * and it is what unblocks the weave), and a later one inside
	 * @ref OXR_ANDROID_HINT_MIN_EMIT_INTERVAL_NS of the last emit is held here
	 * instead. Held rather than dropped — @ref oxr_android_window_hint_flush
	 * delivers it from the frame loop once the gesture goes quiet.
	 *
	 * "Never dropped" holds only WHILE THE APP KEEPS CALLING xrWaitFrame, which
	 * is the delivery vehicle. An app whose last geometry publish lands inside
	 * the quiet window and then stops rendering keeps weaving at the PREVIOUS
	 * answer until it pumps a frame or publishes again. That is the honest
	 * bound, and it is acceptable because the previous answer is a valid one for
	 * a window that has stopped changing: the failure mode is staleness, never a
	 * mismatched layout/buffer pair.
	 */
	/*
	 * Guards EVERY `android_hint_*` field above and below (#1401 review).
	 *
	 * Two app threads reach this block and OpenXR does not require them to be
	 * the same one: `xrSetAndroidWindowGeometryDXR` runs on whatever thread the
	 * app samples its geometry on (a Choreographer callback, in every consumer
	 * we ship), while the coalesced-hint flush runs from `xrWaitFrame` on the
	 * render thread. The fields are not independent — `layout_*` and `buffer_*`
	 * are a PAIR derived together — so a torn interleave hands the app a
	 * layoutSize from one answer and a bufferSize from another, whose composed
	 * transform is not identity. That is the ~0.4 px drift that reads as a
	 * double image in both eyes, arriving silently and only under a race.
	 *
	 * Lock order is hint_mutex -> instance event lock (both writers push events
	 * while holding this); nothing takes this from inside an event push, so
	 * there is no inversion.
	 */
	struct os_mutex android_hint_mutex;
	//! os_mutex_init succeeded, so destroy must run. Session create can fail
	//! between the handle allocation and the init.
	bool android_hint_mutex_ready;
	uint64_t android_hint_last_emit_ns;
	bool android_hint_pending;
	bool android_hint_coalesce_logged;
	int32_t android_hint_pending_layout_w, android_hint_pending_layout_h;
	int32_t android_hint_pending_buffer_w, android_hint_pending_buffer_h;
	int32_t android_hint_pending_x, android_hint_pending_y;
	int32_t android_hint_pending_disp_w, android_hint_pending_disp_h;
	float android_hint_pending_scale;
#endif

	//! True if this is a headless bridge-relay session (XR_DXR_display_info +
	//! XR_MND_headless). The bridge forwards raw DP-tracked eye positions to
	//! a browser-side app, which renders via a separate Chrome session; treat
	//! view poses like a handle app (display-local, no world_head_pos offset).
	bool is_bridge_relay;

	//! True for an in-process HOSTED session (the runtime owns the window)
	//! of an app that enabled XR_DXR_display_info, when the process opted in
	//! with DXR_HOSTED_RAW_VIEWS=1 (#2322). Such a session takes the RAW view
	//! contract of an external-window session (ADR-024 Amendment 1): XrView.pose
	//! is the display processor's eyes relative to the display plane, identity
	//! orientation. For a Windows app under a translation layer that cannot
	//! hand over a native window but does its own view math. Off by default:
	//! a hosted session keeps render-ready views. Read through
	//! oxr_session_views_display_relative(), never on its own.
	bool hosted_raw_views;

	//! XR_DXR_view_rig (#396 W7): per-session rig parse state. A rig chained
	//! on a locate drives the view math for that locate (lifting the
	//! external-window display-centric forcing); locates that chain nothing
	//! keep the default behavior exactly.
	struct oxr_view_rig_state view_rig;

	/*!
	 * XR_DXR_view_rig spec 6 over IPC: the service's travelled rig `L(t)` for
	 * the per-segment locates a service-mode session frames itself (ADR-047
	 * Amendment 3), fetched once per display time and shared by every segment
	 * of that locate. App thread only (xrLocateViews).
	 */
	struct
	{
		bool cached;
		int64_t at_ns;
		bool valid;
		struct xrt_pose travel;
	} seg_rig_travel;

	/*!
	 * XR_DXR_view_rig spec 4 (#2189): the canvas and PHYSICAL display plane the
	 * most recent view locate resolved, for rig-scoped hand joints. Written by
	 * every view locate that resolves one view set for the whole window (the
	 * single-screen path, the majority segment of a stereo split); in service
	 * mode from the SERVICE's reply for that locate (never re-derived here).
	 * Joints are therefore consistent with the latest view locate on this
	 * session. @ref plane_origin is the physical display plane in the head
	 * device's tracking-origin space (before any rig pose replaces it), so a
	 * joint locate in any base space re-expresses it through that device's
	 * origin relation at the joint time.
	 */
	struct
	{
		struct os_mutex lock;
		bool valid;
		XrTime display_time; //!< the view locate's predicted display time
		struct m_view_rig_canvas canvas;
		struct xrt_pose plane_origin;
		/*!
		 * Where the rig chained on that same view locate puts the
		 * display plane, in the tracking-origin space (unscaled) — the
		 * display plane the SESSION sees once it declares a rig. For a
		 * session that owns its canvas (external window) it is the
		 * CANVAS centre through the rig (m_view_rig_canvas_plane), for
		 * any other session the physical display point 0 through the rig.
		 * RIG_LOCAL devices land on it (oxr_space.c,
		 * rig_local_plane_correction). Cleared by a view locate that
		 * chains no rig.
		 */
		bool rig_plane_valid;
		struct xrt_pose rig_plane_origin;
		/*!
		 * XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): the travelled
		 * rig, already scaled into the rig's units (`S_k(L)`), that the
		 * same view locate composed onto its declared pose — what a
		 * following rig-frame hand-joint locate composes onto its own.
		 * In service mode, the one the SERVICE applied (the reply).
		 */
		bool follow_valid;
		struct xrt_pose follow_scaled;
		/*!
		 * RIG_LOCAL_PHYSICAL (ADR-034 Amendment 8): where the same rig
		 * puts the GLASS — a plane-relative pose L lands at
		 * `scale(phys_scale_origin, phys_scale) of (phys_plane_origin o L)`
		 * in the tracking-origin space (m_view_rig_physical_plane). Valid
		 * exactly when @ref rig_plane_valid is; cleared with it.
		 */
		bool phys_plane_valid;
		struct xrt_pose phys_plane_origin;
		struct xrt_pose phys_scale_origin;
		float phys_scale;
	} rig_canvas;

	/*!
	 * XR_DXR_view_rig spec 4 (#2189): the rig last chained on
	 * XrHandJointsLocateInfoEXT — the same parse + clamps as @ref view_rig,
	 * kept apart so a joint locate never changes what the views use. Never
	 * read by the view path (and @ref view_rig never by the joint path): do
	 * not unify them — they are written on different threads.
	 */
	struct oxr_view_rig_state joint_rig;

	//! #2189: the last rig-joints verdict logged for this session (-1 = none yet,
	//! 0 = joints stayed in base space, 1 = mapped) — a WARN on every change.
	int32_t rig_joints_verdict;

	/*!
	 * #1502: the VIEW reference space's eye-centroid offset, expressed in the
	 * VIEW (head device) frame.
	 *
	 * The OpenXR spec defines VIEW as "the view origin, or the centroid of the
	 * view origins if stereo". DisplayXR's head device pose is the DISPLAY
	 * PLANE (and must stay parallax-free - it is the ADR-034 Amendment 2 rig
	 * source), while the eyes xrLocateViews reports sit off it by the nominal
	 * viewer position minus the window-centre offset (ADR-012). So VIEW is the
	 * head pose composed with THIS offset, exactly as ADR-024 Amendment 1
	 * foresaw ("a VIEW-space offset, not a head change").
	 *
	 * Published by @ref oxr_session_locate_views from the poses it just
	 * reported - never re-derived, so runtime VIEW and the app's centroid are
	 * the same number by construction. Consumed by @ref oxr_space_ref_offset on
	 * BOTH legs of every locate (target and base), so a VIEW-based locate and
	 * xrLocateSpace(VIEW, ...) can never disagree.
	 *
	 * Identity until the first qualifying locate (a session that never calls
	 * xrLocateViews keeps the pre-#1502 behaviour), and identity forever for
	 * the RAW classes whose views are display-plane-relative by contract.
	 * Orientation is always identity: the views carry the head orientation.
	 */
	struct os_mutex view_space_offset_lock;
	struct xrt_pose view_space_offset;

#ifdef OXR_HAVE_DXR_desktop_control
	/*!
	 * XR_DXR_desktop_control (ADR-056): the session's common safety layer +
	 * OS backend, created on first use (oxr_desktop_control.c) and destroyed
	 * in session destroy BEFORE the session's events are removed. The mutex
	 * guards only the lazy creation; the object is internally thread-safe.
	 */
	struct os_mutex desktop_control_mutex;
	struct u_desktop_control *desktop_control;
#endif

#ifdef OXR_HAVE_DXR_depth_budget
	//! XR_DXR_depth_budget: the session's transparency, remembered from
	//! xrCreateSession. The rear-depth default is a function of it (a
	//! transparent session with no answer clips at the ZDP, an opaque one is
	//! unrestricted), and by locate time the create-info chain is long gone.
	bool transparent_background;
	//! Last state reported to the app; the event fires only on a CHANGE.
	XrRearDepthBudgetStateDXR rear_depth_budget_state;
	//! False until the first fill - so the first state is not an "event".
	bool rear_depth_budget_state_known;
	//! One-shot: the app chained an unusable XrContentBoundsDXR (v2). A
	//! malformed hint degrades to "unknown" rather than failing the frame,
	//! but it must be said once - a silently ignored hint reads to the app
	//! exactly like one the runtime honoured.
	bool warned_content_bounds_invalid;
	//! One-shot: the same, for an unusable XrContentMaskDXR (v3).
	bool warned_content_mask_invalid;
	/*!
	 * XR_DXR_depth_budget v3: the app's content occupancy mask, copied out
	 * of app memory during xrEndFrame.
	 *
	 * DOUBLE-BUFFERED, and that is the point: the cells the app hands over
	 * are only guaranteed valid until xrEndFrame returns, so they are copied
	 * here and the COPY is what is forwarded to the compositor. Alternating
	 * between two buffers means the copy this frame cannot overwrite the one
	 * the previous frame's forward may still be reading - the compositor
	 * takes its own copy under its lock, but the ordering between the two
	 * threads is not this file's to assume.
	 *
	 * <= 256 KB each (512x512, the extension's own limit), allocated on
	 * first use and freed with the session; an app that never chains a mask
	 * pays nothing.
	 */
	struct
	{
		uint8_t *cells[2];
		size_t cap[2];
		uint32_t next; //!< Buffer the next copy goes into.
	} content_mask;
#endif

#ifdef OXR_HAVE_DXR_cursor_depth
	//! XR_DXR_cursor_depth (ADR-046): the cursor's disparity filter. Touched
	//! only by a locate that chains an XrCursorDepthHintDXR - a session that
	//! never sends a hint never steps it.
	struct u_cursor_depth_filter cursor_depth_filter;
#ifdef OXR_HAVE_DXR_stereo_comfort
	//! XR_DXR_stereo_comfort: the last tracked eyes' mean distance from the
	//! display plane (in-process locate), for a locate that chains no raw block.
	float comfort_eye_z_m;
	bool comfort_eye_tracked;
#endif
	//! XR_DXR_cursor_depth v3: HYBRID anchor state, beside the filter and
	//! under the same rule (only a hinted locate touches it). Dropped
	//! whenever the filter re-primes.
	struct u_cursor_depth_anchor cursor_depth_anchor;

	/*!
	 * XR_DXR_cursor_depth v2, depth-layer source (ADR-046 Phase 3a).
	 *
	 * ZERO COST UNLESS REQUESTED: everything here stays zero, and xrEndFrame
	 * pays one bool test (@ref armed), unless a locate chained
	 * XrCursorDepthSourceDXR(SUBMITTED_DEPTH) on its hint. The compositor is
	 * only ever handed a request on a frame that was armed.
	 */
	struct
	{
		//! Set by a locate that requested the source, cleared by the next xrEndFrame.
		bool armed;
		//! Cursor + footprint (canvas-normalised) from that locate.
		float u, v, radius_u, radius_v;
		//! Active view count of that locate: the outermost pair is [0] and [n-1].
		uint32_t active_view_count;
		//! Tag of the next request; 0 is never used, so a zeroed result never matches.
		uint64_t next_tag;
		//! What each in-flight request read, by tag % 8: the layer's own
		//! space, poses, fovs and depth ranges (the compositor's poses are in
		//! the runtime's space, not the app's, so they are not used).
		struct
		{
			uint64_t tag;
			XrSpace space;
			struct u_cursor_depth_view view[U_CURSOR_DEPTH_PATCH_VIEWS];
			struct u_cursor_depth_layer_depth depth[U_CURSOR_DEPTH_PATCH_VIEWS];
		} frames[8];
		bool announced;        //!< one-shot WARN on first activation
		bool warned_no_reader; //!< one-shot WARN: compositor cannot read depth
		bool warned_space;     //!< one-shot WARN: layer space != locate space
		bool warned_no_layer;  //!< one-shot WARN: armed frame had no depth layer
	} cursor_depth_source;

	/*!
	 * XR_DXR_cursor_depth v7, measured disparity (ADR-046 Amendment 3).
	 *
	 * ZERO COST UNLESS REQUESTED: everything here stays zero, and xrEndFrame
	 * pays one bool test (@ref armed), unless a locate chained
	 * XrCursorDepthSourceDXR(MEASURED_DISPARITY) on its hint with the pointer
	 * over the canvas. One request per armed frame, so at most one
	 * measurement per submitted frame.
	 */
	struct
	{
		//! Set by a locate that requested the measurement, cleared by the next xrEndFrame.
		bool armed;
		//! Cursor (canvas-normalised) and sprite height (canvas heights) from that locate.
		float u, v, height;
		//! Active view count of that locate: the outermost pair is [0] and [n-1].
		uint32_t active_view_count;
		//! Tag of the last request; 0 is never used, so a zeroed result never matches.
		uint64_t next_tag;
		bool announced;        //!< one-shot WARN on first activation
		bool warned_no_reader; //!< one-shot WARN: compositor cannot measure
	} cursor_measure;

	/*!
	 * XR_DXR_cursor_depth v5, the runtime draws the cursor (ADR-046
	 * Amendment 2 B).
	 *
	 * ZERO COST UNLESS REQUESTED: everything here stays zero, and xrEndFrame
	 * pays one bool test (@ref armed), unless a locate chained
	 * XrCursorDepthDrawInfoDXR on its hint and the placement was active. The
	 * compositor is only ever handed a draw request on an armed frame.
	 */
	struct
	{
		//! Set by a locate whose placement is active and that asked for the
		//! draw, cleared by the next xrEndFrame.
		bool armed;
		//! What that locate reported as willDraw; xrEndFrame draws only if set.
		bool will_draw;
		//! That locate's space; the projection layer must be in it.
		XrSpace space;
		//! Placement: hotspot point and display-plane orientation, in @ref space.
		struct xrt_vec3 position;
		struct xrt_quat orientation;
		//! One sprite unit: the canvas height scaled by the placement's t.
		float unit;
		//! The placement's filtered disparity (drives the crosstalk
		//! softening, u_cursor_draw_soften).
		float disparity;
		//! That locate's ACTIVE view count. A projection layer may carry more
		//! views (an app submitting for the worst-case mode under
		//! PRIMARY_MULTIVIEW_DXR); only the active ones are tiles, so the
		//! request is capped to this.
		uint32_t view_count;
		//! The app's sprite, or NULL for the default look.
		struct oxr_swapchain *image;
		float hot_u, hot_v, size_m;
		//! XR_DXR_display_zones (#1949): the arming locate was zone-scoped
		//! (the hint rode the locate of the zone under the pointer); the
		//! frame's zone layer with @ref zone_id carries the views to draw with.
		bool zone_valid;
		uint32_t zone_id;
		//! Multi-screen M3 (ADR-047): the arming locate split the window per
		//! screen and placed the cursor with the view set of the segment under
		//! the pointer - views [segment_first_view, + view_count) of the
		//! frame's projection layer, at segment_rect of segment_canvas
		//! (window px).
		bool segment_valid;
		uint32_t segment_first_view;
		struct xrt_rect segment_rect;
		struct xrt_rect segment_canvas;
		//! The last armed frame could not draw (projection layer in another
		//! space, a zones frame without the hinted zone, no projection
		//! layer): locates in the same
		//! space report willDraw = false, and keep arming so xrEndFrame can
		//! clear this once a frame is drawable again.
		bool cannot_draw;
		//! The last armed frame's placement did not map to cursor pixels in
		//! the SUBMITTED views (u_cursor_draw_placement_drawable), or its
		//! sprite had no released image: the next locate reports willDraw =
		//! false, and xrEndFrame clears this once a frame is drawable again.
		bool draw_failed;
		/*!
		 * #1952: what the compositor did with the last request handed to
		 * it - drew, or refused for a reason only it can see (no display
		 * info, a multi-screen routed frame, a sprite it cannot sample, a
		 * failed default-look upload, ...). Written by the compositor during
		 * xrt_comp_layer_commit through the request's report pointer, folded
		 * into @ref refusal_latch right after it.
		 */
		struct u_cursor_draw_report report;
		//! A request carrying @ref report was handed for this commit.
		bool report_pending;
		//! A compositor refusal latches willDraw = false until a commit
		//! draws (or, report-only, would draw) again.
		struct u_cursor_draw_latch refusal_latch;
		bool announced;       //!< one-shot WARN on first activation
		bool warned_undrawable; //!< one-shot WARN: placement maps to no cursor pixels
		bool warned_backend;  //!< one-shot WARN: compositor cannot draw
		bool warned_space;    //!< one-shot WARN: layer space != locate space
		bool warned_no_layer; //!< one-shot WARN: armed frame had no projection layer
		bool warned_image;    //!< one-shot WARN: sprite swapchain unusable
		bool warned_zone;     //!< one-shot WARN: zones frame without the hinted zone
	} cursor_draw;
#endif

#ifdef OXR_HAVE_DXR_display_zones
	//! XR_DXR_display_zones (ADR-027): per-session zone bookkeeping. The
	//! located[] ring records recent zone-scoped locates for the
	//! VALIDATE_BIT locate<->submit cross-checks (approximate, one-shot
	//! WARNs only); the warned_* latches keep every diagnostic one-shot
	//! per session. Zones themselves are stateless per-frame data.
	struct
	{
		struct
		{
			uint32_t id;
			XrRect2Di rect;
		} located[OXR_DISPLAY_ZONES_MAX_ZONES_3D];
		uint32_t located_count;
		uint32_t located_next_slot;
		bool warned_bad_locate_rect;
		bool warned_no_compositor_consumer;
		bool warned_depth_ignored;
		bool warned_validate_unlocated;
		bool warned_validate_rect_mismatch;
		bool warned_frame_end_info_legacy;
	} display_zones;
#endif

#ifdef OXR_HAVE_DXR_weave
	//! XR_DXR_weave (#625): per-session weave-service bookkeeping. The weaved
	//! output texture + fence are runtime-allocated and persistent (re-used
	//! across frames), so their shared HANDLEs are handed to the caller ONCE —
	//! on the first xrWeaveSubmitDXR and again whenever the output is
	//! re-allocated (window resize → dims change). @c exported latches the
	//! one-shot; @c last_w/last_h detect the resize re-export.
	//!
	//! #1427: the latch is armed only when the export actually produced the
	//! handles this platform is expected to produce (@ref oxr_weave_latch.h) —
	//! it used to be armed unconditionally, which turned a transient export
	//! miss into a NULL @c weavedTexture for the life of the session. The two
	//! @c warned_ flags keep the field log's latch class visible at one WARN
	//! each per session (never per frame).
	struct
	{
		//! The implicit window's; a window object has its own.
		struct oxr_weave_handed_out out;
		//! XR_DXR_weave v24: xrWeaveGetInputFenceDXR succeeded on this session.
		bool input_fence_exported;
	} weave;

	//! XR_DXR_weave v27 (ADR-067): which kind of window this session weaves
	//! (enum oxr_weave_session_kind). Set once, by the first call that
	//! succeeds as one kind, for the session's life.
	xrt_atomic_s32_t weave_kind;
	//! The session's window objects; NULL until its first create attempt, so a
	//! session that never makes one carries nothing (oxr_weave_window.c).
	struct oxr_weave_windows *weave_windows;
#endif

	//! True if this session has successfully called xrActivateSpatialWorkspaceDXR
	//! and is currently the active workspace controller (#234).
	//! Workspace controllers are graphics-bound IPC sessions (typically the
	//! shell process rendering its own chrome), so `compositor != NULL`.
	//! The original `xrRequestDisplayRenderingModeDXR` gate exempts headless
	//! sessions via `compositor == NULL` — that misses graphics-bound
	//! controllers like the shell. This flag distinguishes them so they keep
	//! their legitimate mode authority. Set in oxr_xrActivateSpatialWorkspaceDXR;
	//! cleared in oxr_xrDeactivateSpatialWorkspaceDXR.
	bool is_active_workspace_controller;

	//! True if display hardware is currently in 3D mode.
	bool hardware_display_3d;

	/*!
	 * Auto hardware 2D while the session submits one flat picture for every
	 * view (util/u_mono_auto_2d.h, oxr_session_mono_auto_2d_frame). While
	 * engaged the panel is 2D but @ref hardware_display_3d keeps the
	 * session's own choice: the compositor holds 2D over it and restores it
	 * on release.
	 */
	struct u_mono_auto_2d mono_auto_2d;
	//! The active rendering mode's view count at auto-2D ENTER: what
	//! xrLocateViews keeps reporting while the hold is on (presentation-only).
	uint32_t mono_auto_2d_view_count;
	//! The app chose a display mode itself (xrRequestDisplayModeDXR or
	//! xrRequestDisplayRenderingModeDXR): auto-2D stays out of its way for
	//! the rest of the session.
	bool display_mode_explicit;
	//! The session's compositor cannot enact auto-2D (said once, then the
	//! detector is off for the session).
	bool mono_auto_2d_unsupported;

	/*!
	 * ADR-062 D1: the in-process compositor last reported the session's window
	 * hidden (oxr_session_visibility_poll). While hidden the lens is 2D but
	 * @ref hardware_display_3d keeps the session's own choice, which the
	 * compositor restores on return.
	 */
	bool window_hidden_seen;
	//! ADR-062 D1: a 3D request was denied with WINDOW_HIDDEN and is owed its
	//! answer (a hardware-3D event) when the window is seen again. The only
	//! visibility edge that is reported as a hardware state change.
	bool window_hidden_3d_owed;

	/*!
	 * ADR-062 D4 (XR_DXR_window_visibility). @ref active gates everything:
	 * a session the extension does not cover and the force lever leaves off
	 * never sees a session-state change from window visibility.
	 */
	struct
	{
		bool active;        //!< the extension is enabled, or the force lever applies
		bool events;        //!< the instance enabled the extension: queue the events
		bool opted_in;      //!< XrSessionWindowVisibilityInfoDXR::demoteWhenHidden
		//! For a session that did not opt in: the default (minimize), off, or the test lever
		enum u_wv_demote_force force;
		struct u_wv_report last; //!< what the app was last told (starts visible)
		//! Held at SYNCHRONIZED: the state machine reads visible/focused as false.
		bool demoted;
	} window_visibility;

	//! Active eye tracking mode (0=MANAGED, 1=MANUAL). Default: 0 (MANAGED).
	uint32_t eye_tracking_mode;

#ifdef XRT_OS_ANDROID
	//! What this session last told the runtime's session registry (P2b,
	//! oxr_session_status.c). key 0 = never reported.
	struct oxr_session_status_report
	{
		uint32_t key;
		bool sent;
		uint32_t mode;
		bool display_3d;
		int32_t tracking;
		bool visible;
		bool focused;
		uint64_t last_sent_ns;
	} status_report;
#endif

	//! Last derived isTracking value (#441): -1 = no sample yet, else 0/1.
	//! Edge detection in the xrLocateViews path pushes
	//! XrEventDataEyeTrackingStateChangedDXR on change.
	int32_t last_is_tracking;

	//! ADR-047 Amendment 7: the session-level isTracking is the OR over every
	//! DP presenting for the session (own + other segments), debounced on a
	//! screen hand-over (util/u_tracking_any.h). Advanced only by the locate
	//! that publishes the session-level side effects.
	struct u_tracking_any tracking_any;
	//! Set by oxr_session_locate_views around the locates it makes: whether
	//! any segment OTHER than the one whose eyes the side-effects locate uses
	//! has a DP reporting a viewer, and how many such DPs answered (0 = the
	//! window is on one screen: the single-screen rule, unchanged).
	bool locate_others_tracked;
	uint32_t locate_others_count;
	//! Change-only log latch: the session reads tracked only through another
	//! screen's DP (the rig's proof that Amendment 7 is live).
	bool tracking_via_other;

	//! XR_DXR_display_info v25: the app's last xrLocateViews chained
	//! XrViewLocateFixedViewerDXR with fixedViewer set. Read by the runtime's
	//! own per-frame locate (oxr_session_frame_view_cameras), which chains
	//! nothing of the app's, so it asks for a viewer exactly when the app did.
	bool locate_fixed_viewer;
	//! What the service was last told about the above (IPC sessions only):
	//! 0 = nothing yet, 1 = not fixed, 2 = fixed. Sent on change only.
	uint8_t ipc_fixed_viewer_sent;

	//! Cached rendering mode index for detecting compositor-driven mode changes.
	uint32_t last_rendering_mode_index;

	//! ADR-066 C1: the head's slot-table generation this session last told
	//! the app about (u_device_rendering_modes_generation). A change is a live
	//! config switch: oxr_session_poll queues an equal-index
	//! XrEventDataRenderingModeChangedDXR.
	uint32_t rendering_mode_generation;
	//! When this session was last sent XrEventDataRenderingModeTableChangedDXR
	//! (monotonic ns; 0 = never): at most one per second, coalesced.
	uint64_t rendering_mode_table_event_ns;

	/*!
	 * ADR-047 Amendment 10: the table this session's app is told — its
	 * window's screen(s), from the compositor's segment table (each locate
	 * refreshes it). Invalid = the head device's table (the window is on the
	 * session screen, or nothing segments it). Answered by
	 * xrEnumerateDisplayRenderingModesDXR; a change bumps
	 * @ref eff_table_gen and oxr_session_poll sends
	 * XrEventDataRenderingModeTableChangedDXR once @ref eff_table_gen_told
	 * catches up (the same one-per-second rule).
	 */
	struct xrt_effective_mode_table eff_table;
	uint32_t eff_table_gen;
	uint32_t eff_table_gen_told;

	//! (#1041's end->begin restore memory moved to oxr_system — see
	//! oxr_system::ended_rendering_mode_index.)

	//! Last recommended per-view render size polled at frame end (#439
	//! Phase 3 Q4): 0 = no sample yet (baseline set without firing), else
	//! edge detection pushes XrEventDataLocal3DZoneViewSizeChangedDXR.
	uint32_t last_local2d_view_w;
	uint32_t last_local2d_view_h;

	/*!
	 * #1488 PR B: last window metrics this session pulled, so the frame-end
	 * view-size poll does not add a second IPC round trip per frame.
	 *
	 * oxr_session_get_window_metrics() is ALREADY called once per
	 * xrLocateViews (oxr_session_locate_views) for every IPC session, and
	 * over IPC that is a real round trip. It refreshes this cache on every
	 * successful call; oxr_session_get_window_metrics_cached() serves the
	 * frame-end poll from it and only calls through when the sample is
	 * older than @ref OXR_VIEWS_CHANGE_WM_MAX_AGE_NS (a session that
	 * located no views this frame). Steady state therefore costs zero extra
	 * IPC, and the poll sees exactly the rect the frame was located
	 * against, which is the correct geometry to publish for that frame.
	 */
	struct xrt_window_metrics last_window_metrics;
	bool last_window_metrics_valid;
	uint64_t last_window_metrics_ns; //!< os_monotonic_get_ns() at the last refresh. 0 = never.

	//! True if XR_EXT_win32_appcontainer_compatible was enabled (Chrome WebXR).
	//! Used to delay session state transitions for AppContainer sandbox compatibility.
	bool is_appcontainer;

	//! For AppContainer apps: true after SYNCHRONIZED state has been polled by app.
	//! Used to delay VISIBLE/FOCUSED until the poll AFTER SYNCHRONIZED is delivered.
	bool appcontainer_synchronized_polled;

	struct oxr_session *next;

	XrSessionState state;

	/*!
	 * There is a extra state between xrBeginSession has been called and
	 * the first xrEndFrame has been called. These are to track this.
	 */
	bool has_ended_once;

	bool compositor_visible;
	bool compositor_focused;

	// the number of xrWaitFrame calls that did not yet have a corresponding
	// xrEndFrame or xrBeginFrame (discarded frame) call
	int active_wait_frames;
	struct os_mutex active_wait_frames_lock;

	bool frame_started;
	bool exiting;

	/*!
	 * #1528: the active rendering mode's view count as latched at this
	 * frame's xrBeginFrame. 0 = unknown (nothing begun yet, or the mode was
	 * not readable then).
	 *
	 * The app renders the frame it was told about when it BEGAN it. A
	 * 2D->3D mode switch lands mid-frame — the runtime flips the panel while
	 * the app is already rendering the single view the 1-view mode called
	 * for — so judging the submitted viewCount only against the mode live at
	 * xrEndFrame rejected exactly one in-flight frame per crossing. The
	 * runtime owns the switch, so it owns the one-frame grace:
	 * @ref oxr_view_count_ok_for_stereo takes this alongside the live count.
	 *
	 * Written only from oxr_session_frame_begin, so it is one frame wide by
	 * construction — the next xrBeginFrame overwrites it with the new mode.
	 */
	uint32_t frame_begin_mode_view_count;

	/*!
	 * #999: the runtime-owned window was closed by the user (ESC / X / Alt+F4)
	 * on an in-process native-compositor session, so the runtime owes the app
	 * a graceful exit. Armed from xrWaitFrame (the only entry point the
	 * compositor can report it through — @ref XRT_ERROR_COMPOSITOR_WINDOW_CLOSED)
	 * and consumed once by the next @ref oxr_session_poll, which then runs the
	 * same state machine the out-of-process path gets from
	 * @ref XRT_SESSION_EVENT_EXIT_REQUEST. Out-of-process sessions never set it.
	 */
	bool runtime_exit_pending;

	/*!
	 * A compositor call reported the graphics device lost
	 * (@ref XRT_ERROR_COMPOSITOR_DEVICE_LOST — a display hotplug or driver
	 * reset; see oxr_session_device_lost()). `has_lost` is set
	 * at the same moment; this flag is consumed once by the next
	 * @ref oxr_session_poll, which queues the XR_SESSION_STATE_LOSS_PENDING
	 * state change — the same transition the service can request with
	 * @ref XRT_SESSION_EVENT_LOSS_PENDING.
	 */
	bool runtime_loss_pending;

	struct
	{
		int64_t waited;
		int64_t begun;
	} frame_id;

	struct oxr_frame_sync frame_sync;

	/*!
	 * Used to implement precise extra sleeping in wait frame.
	 */
	struct os_precise_sleeper sleeper;

	/*!
	 * An array of action set attachments that this session owns.
	 *
	 * If non-null, this means action sets have been attached to this
	 * session.
	 */
	struct oxr_action_set_attachment *act_set_attachments;

	/*!
	 * Length of @ref oxr_session::act_set_attachments.
	 */
	size_t action_set_attachment_count;

	/*!
	 * A map of action set key to action set attachments.
	 *
	 * If non-null, this means action sets have been attached to this
	 * session, since this map points to elements of
	 * oxr_session::act_set_attachments
	 */
	struct u_hashmap_int *act_sets_attachments_by_key;

	/*!
	 * A map of action key to action attachment.
	 *
	 * The action attachments are actually owned by the action set
	 * attachments, but we own the action set attachments, so this is OK.
	 *
	 * If non-null, this means action sets have been attached to this
	 * session, since this map points to @p oxr_action_attachment members of
	 * @ref oxr_session::act_set_attachments elements.
	 */
	struct u_hashmap_int *act_attachments_by_key;

	/*!
	 * Clone of all suggested binding profiles at the point of action set/session attachment.
	 * @ref oxr_session_attach_action_sets
	 */
	size_t profiles_on_attachment_size;
	struct oxr_interaction_profile **profiles_on_attachment;

	/*!
	 * Currently bound interaction profile.
	 * @{
	 */

#define OXR_PATH_MEMBER(X) XrPath X;

	OXR_FOR_EACH_VALID_SUBACTION_PATH(OXR_PATH_MEMBER)
#undef OXR_PATH_MEMBER
	/*!
	 * @}
	 */

	/*!
	 * IPD, to be expanded to a proper 3D relation.
	 */
	float ipd_meters;

	/*!
	 * Frame timing debug output.
	 */
	bool frame_timing_spew;

	//! Extra sleep in wait frame.
	uint32_t frame_timing_wait_sleep_ms;

	/*!
	 * To pipe swapchain creation to right code.
	 */
	XrResult (*create_swapchain)(struct oxr_logger *,
	                             struct oxr_session *sess,
	                             const XrSwapchainCreateInfo *,
	                             struct oxr_swapchain **);

	/*! initial relation of head in "global" space.
	 * Used as reference for local space.  */
	struct xrt_space_relation local_space_pure_relation;

	bool has_lost;

	//! Synthetic-input state for XR_EXT_conformance_automation (CTS).
	//! Only touched when the extension is enabled; @ref oxr_conformance_state::inited
	//! is false otherwise.
	struct oxr_conformance_state conformance;

#ifdef XRT_OS_WINDOWS
	/*!
	 * Tier 0 modal-dialog hook (XR_OS_WINDOWS, workspace shell only).
	 *
	 * When `DISPLAYXR_WORKSPACE_SESSION=1` and the runtime hides the app's
	 * HWND (`oxr_session.c` ShowWindow(SW_HIDE) site), we additionally
	 * create an offscreen visible owner window and install a `WH_CBT` hook
	 * on the app UI thread. The hook re-parents owned modal popups (file
	 * dialogs, MessageBox) from the hidden HWND to this visible owner, so
	 * the dialog's z-order / focus-restore / taskbar chain works. See
	 * `oxr_workspace_modal_win32.c` for the implementation, GH #227 for
	 * design context.
	 *
	 * Both fields are NULL when not in workspace mode (or on a platform
	 * other than Windows).
	 */
	void *workspace_modal_dialog_owner; //!< HWND, opaque to portable code.
	void *workspace_modal_cbt_hook;     //!< HHOOK, opaque to portable code.
#endif
};

/*!
 * True when this session's views are DISPLAY-PLANE-RELATIVE (the RAW contract,
 * ADR-024 Amendment 1): its display plane is the identity at the head's
 * tracking origin instead of the head device pose. External-window sessions,
 * bridge relays, and hosted sessions that opted into raw views (#2322).
 */
static inline bool
oxr_session_views_display_relative(const struct oxr_session *sess)
{
	return sess->has_external_window || sess->is_bridge_relay || sess->hosted_raw_views;
}

/*!
 * Returns XR_SUCCESS or XR_SESSION_LOSS_PENDING as appropriate.
 *
 * @public @memberof oxr_session
 */
static inline XrResult
oxr_session_success_result(struct oxr_session *session)
{
	switch (session->state) {
	case XR_SESSION_STATE_LOSS_PENDING: return XR_SESSION_LOSS_PENDING;
	default: return XR_SUCCESS;
	}
}

/*!
 * Returns XR_SUCCESS, XR_SESSION_LOSS_PENDING, or XR_SESSION_NOT_FOCUSED, as
 * appropriate.
 *
 * @public @memberof oxr_session
 */
static inline XrResult
oxr_session_success_focused_result(struct oxr_session *session)
{
	switch (session->state) {
	case XR_SESSION_STATE_LOSS_PENDING: return XR_SESSION_LOSS_PENDING;
	case XR_SESSION_STATE_FOCUSED: return XR_SUCCESS;
	default: return XR_SESSION_NOT_FOCUSED;
	}
}

#ifdef OXR_HAVE_FB_display_refresh_rate
XrResult
oxr_session_get_display_refresh_rate(struct oxr_logger *log, struct oxr_session *sess, float *displayRefreshRate);

XrResult
oxr_session_request_display_refresh_rate(struct oxr_logger *log, struct oxr_session *sess, float displayRefreshRate);
#endif // OXR_HAVE_FB_display_refresh_rate

/*!
 * dpad settings we need extracted from XrInteractionProfileDpadBindingEXT
 *
 * @ingroup oxr_input
 */
struct oxr_dpad_settings
{
	float forceThreshold;
	float forceThresholdReleased;
	float centerRegion;
	float wedgeAngle;
	bool isSticky;
};

/*!
 * dpad binding extracted from XrInteractionProfileDpadBindingEXT
 */
struct oxr_dpad_binding_modification
{
	XrPath binding;
	struct oxr_dpad_settings settings;
};

/*!
 * A entry in the dpad state for one action set.
 *
 * @ingroup oxr_input
 */
struct oxr_dpad_entry
{
#ifdef XR_EXT_dpad_binding
	struct oxr_dpad_binding_modification dpads[4];
	uint32_t dpad_count;
#endif

	uint64_t key;
};

/*!
 * Holds dpad binding state for a single interaction profile.
 *
 * @ingroup oxr_input
 */
struct oxr_dpad_state
{
	struct u_hashmap_int *uhi;
};

/*!
 * dpad emulation settings from oxr_interaction_profile
 */
struct oxr_dpad_emulation
{
	enum oxr_subaction_path subaction_path;
	XrPath *paths;
	uint32_t path_count;
	enum xrt_input_name position;
	enum xrt_input_name activate; // Can be zero
};

/*!
 * A single interaction profile.
 */
struct oxr_interaction_profile
{
	XrPath path;

	//! Used to lookup @ref xrt_binding_profile for fallback.
	enum xrt_device_name xname;

	//! Name presented to the user.
	const char *localized_name;

	struct oxr_binding *bindings;
	size_t binding_count;

	struct oxr_dpad_emulation *dpads;
	size_t dpad_count;

	struct oxr_dpad_state dpad_state;
};

/*!
 * Interaction profile binding state.
 */
struct oxr_binding
{
	XrPath *paths;
	uint32_t path_count;

	//! Name presented to the user.
	const char *localized_name;

	enum oxr_subaction_path subaction_path;

	uint32_t act_key_count;
	uint32_t *act_keys;
	//! store which entry in paths was suggested, for each action key
	uint32_t *preferred_binding_path_index;

	enum xrt_input_name input;
	enum xrt_input_name dpad_activate;

	enum xrt_output_name output;
};

/*!
 * @defgroup oxr_input OpenXR input
 * @ingroup oxr_main
 *
 * @brief The action-set/action-based input subsystem of OpenXR.
 *
 *
 * Action sets are created as children of the Instance, but are primarily used
 * with one or more Sessions. They may be used with multiple sessions at a time,
 * so we can't just put the per-session information directly in the action set
 * or action. Instead, we have the `_attachment `structures, which mirror the
 * action sets and actions but are rooted under the Session:
 *
 * - For every action set attached to a session, that session owns a @ref
 *   oxr_action_set_attachment.
 * - For each action in those attached action sets, the action set attachment
 *   owns an @ref oxr_action_attachment.
 *
 * We go from the public handle to the `_attachment` structure by using a `key`
 * value and a hash map: specifically, we look up the
 * oxr_action_set::act_set_key and oxr_action::act_key in the session.
 *
 * ![](monado-input-class-relationships.drawio.svg)
 */

/*!
 * A parsed equivalent of a list of sub-action paths.
 *
 * If @p any is true, then no paths were provided, which typically means any
 * input is acceptable.
 *
 * @ingroup oxr_main
 * @ingroup oxr_input
 */
struct oxr_subaction_paths
{
	bool any;
#define OXR_SUBPATH_MEMBER(X) bool X;
	OXR_FOR_EACH_SUBACTION_PATH(OXR_SUBPATH_MEMBER)
#undef OXR_SUBPATH_MEMBER
};

/*!
 * Helper function to determine if the set of paths in @p a is a subset of the
 * paths in @p b.
 *
 * @public @memberof oxr_subaction_paths
 */
static inline bool
oxr_subaction_paths_is_subset_of(const struct oxr_subaction_paths *a, const struct oxr_subaction_paths *b)
{
#define OXR_CHECK_SUBACTION_PATHS(X)                                                                                   \
	if (a->X && !b->X) {                                                                                           \
		return false;                                                                                          \
	}
	OXR_FOR_EACH_SUBACTION_PATH(OXR_CHECK_SUBACTION_PATHS)
#undef OXR_CHECK_SUBACTION_PATHS
	return true;
}

/*!
 * The data associated with the attachment of an Action Set (@ref
 * oxr_action_set) to as Session (@ref oxr_session).
 *
 * This structure has no pointer to the @ref oxr_action_set that created it
 * because the application is allowed to destroy an action before the session,
 * which should change nothing except not allow the application to use the
 * corresponding data anymore.
 *
 * @ingroup oxr_input
 *
 * @see oxr_action_set
 */
struct oxr_action_set_attachment
{
	//! Owning session.
	struct oxr_session *sess;

	//! Action set refcounted data
	struct oxr_action_set_ref *act_set_ref;

	//! Unique key for the session hashmap.
	uint32_t act_set_key;

	//! Which sub-action paths are requested on the latest sync.
	struct oxr_subaction_paths requested_subaction_paths;

	//! An array of action attachments we own.
	struct oxr_action_attachment *act_attachments;

	/*!
	 * Length of @ref oxr_action_set_attachment::act_attachments.
	 */
	size_t action_attachment_count;
};

/*!
 * De-initialize an action set attachment and its action attachments.
 *
 * Frees the action attachments, but does not de-allocate the action set
 * attachment.
 *
 * @public @memberof oxr_action_set_attachment
 */
void
oxr_action_set_attachment_teardown(struct oxr_action_set_attachment *act_set_attached);


/*!
 * The state of a action input.
 *
 * @ingroup oxr_input
 *
 * @see oxr_action_attachment
 */
struct oxr_action_state
{
	/*!
	 * The actual value - must interpret using action type
	 */
	union xrt_input_value value;

	//! Is this active (bound and providing input)?
	bool active;

	// Was this changed.
	bool changed;

	//! When was this last changed.
	XrTime timestamp;
};

/*!
 * A input action pair of a @ref xrt_input and a @ref xrt_device, along with the
 * required transform.
 *
 * @ingroup oxr_input
 *
 * @see xrt_device
 * @see xrt_input
 */
struct oxr_action_input
{
	struct xrt_device *xdev;                // Used for poses and transform is null.
	struct xrt_input *input;                // Ditto
	enum xrt_input_name dpad_activate_name; // used to activate dpad emulation if present
	struct xrt_input *dpad_activate;        // used to activate dpad emulation if present
	struct oxr_input_transform *transforms;
	size_t transform_count;
	XrPath bound_path;
};

/*!
 * A output action pair of a @ref xrt_output_name and a @ref xrt_device.
 *
 * @ingroup oxr_input
 *
 * @see xrt_device
 * @see xrt_output_name
 */
struct oxr_action_output
{
	struct xrt_device *xdev;
	enum xrt_output_name name;
	XrPath bound_path;
};


/*!
 * The set of inputs/outputs for a single sub-action path for an action.
 *
 * Each @ref oxr_action_attachment has one of these for every known sub-action
 * path in the spec. Many, or even most, will be "empty".
 *
 * A single action will either be input or output, not both.
 *
 * @ingroup oxr_input
 *
 * @see oxr_action_attachment
 */
struct oxr_action_cache
{
	struct oxr_action_state current;

	size_t input_count;
	struct oxr_action_input *inputs;

	int64_t stop_output_time;
	size_t output_count;
	struct oxr_action_output *outputs;
};

/*!
 * Data associated with an Action that has been attached to a Session.
 *
 * More information on the action vs action attachment and action set vs action
 * set attachment parallel is in the docs for @ref oxr_input
 *
 * @ingroup oxr_input
 *
 * @see oxr_action
 */
struct oxr_action_attachment
{
	//! The owning action set attachment
	struct oxr_action_set_attachment *act_set_attached;

	//! This action's refcounted data
	struct oxr_action_ref *act_ref;

	/*!
	 * The corresponding session.
	 *
	 * This will always be valid: the session outlives this object because
	 * it owns act_set_attached.
	 */
	struct oxr_session *sess;

	//! Unique key for the session hashmap.
	uint32_t act_key;


	/*!
	 * For pose actions any subaction paths are special treated, at bind
	 * time we pick one subaction path and stick to it as long as the action
	 * lives.
	 */
	struct oxr_subaction_paths any_pose_subaction_path;

	struct oxr_action_state any_state;

#define OXR_CACHE_MEMBER(X) struct oxr_action_cache X;
	OXR_FOR_EACH_SUBACTION_PATH(OXR_CACHE_MEMBER)
#undef OXR_CACHE_MEMBER
};

/*!
 * @}
 */


// [QTRACE] pose-path tracer helpers (oxr_space.c), off unless DXR_QTRACE=1.
// See docs/reference/debug-logging.md § Opt-in tracers.
const char *
oxr_qtrace_space_str(const struct oxr_space *spc);
bool
oxr_qtrace_enabled(void);

static inline bool
oxr_space_type_is_reference(enum oxr_space_type space_type)
{
	switch (space_type) {
	case OXR_SPACE_TYPE_REFERENCE_VIEW:
	case OXR_SPACE_TYPE_REFERENCE_LOCAL:
	case OXR_SPACE_TYPE_REFERENCE_LOCAL_FLOOR:
	case OXR_SPACE_TYPE_REFERENCE_STAGE:
	case OXR_SPACE_TYPE_REFERENCE_UNBOUNDED_MSFT:
	case OXR_SPACE_TYPE_REFERENCE_COMBINED_EYE_VARJO:
	case OXR_SPACE_TYPE_REFERENCE_LOCALIZATION_MAP_ML:
		// These are reference spaces.
		return true;

	case OXR_SPACE_TYPE_ACTION:
	case OXR_SPACE_TYPE_XDEV_POSE:
		// These are not reference spaces.
		return false;
	}

	// Handles invalid value.
	return false;
}


/*!
 * Can be one of several reference space types, or a space that is bound to an
 * action.
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrSpace}
 * @extends oxr_handle_base
 */
struct oxr_space
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this space.
	struct oxr_session *sess;

	//! Pose that was given during creation.
	struct xrt_pose pose;

	//! Action key from which action this space was created from.
	uint32_t act_key;

	//! What kind of space is this?
	enum oxr_space_type space_type;

	//! Which sub action path is this?
	struct oxr_subaction_paths subaction_paths;

	struct
	{
		struct xrt_space *xs;
		struct xrt_device *xdev;
		enum xrt_input_name name;
	} action;

	struct
	{
		struct xrt_space *xs;
		//! The device the pose space follows; NULL for a DISPLAY space
		//! (whose plane is not a device pose). Read for the RIG_LOCAL
		//! re-base in oxr_space.c.
		struct xrt_device *xdev;
	} xdev_pose;
};

/*!
 * A set of images used for rendering.
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrSwapchain}
 * @extends oxr_handle_base
 */
struct oxr_swapchain
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this swapchain.
	struct oxr_session *sess;

	//! Compositor swapchain.
	struct xrt_swapchain *swapchain;

	//! Swapchain size.
	uint32_t width, height;

	//! For 1 is 2D texture, greater then 1 2D array texture.
	uint32_t array_layer_count;

	//! The number of cubemap faces.  6 for cubemaps, 1 otherwise.
	uint32_t face_count;

	struct
	{
		enum oxr_image_state state;
	} images[XRT_MAX_SWAPCHAIN_IMAGES];

	struct
	{
		size_t num;
		struct u_index_fifo fifo;
	} acquired;

	struct
	{
		bool yes;
		int index;
	} inflight; // This is the image that the app is working on.

	struct
	{
		bool yes;
		int index;
	} released;

	// Is this a static swapchain, needed for acquire semantics.
	bool is_static;


	XrResult (*destroy)(struct oxr_logger *, struct oxr_swapchain *);

	XrResult (*enumerate_images)(struct oxr_logger *,
	                             struct oxr_swapchain *,
	                             uint32_t,
	                             XrSwapchainImageBaseHeader *);

	XrResult (*acquire_image)(struct oxr_logger *,
	                          struct oxr_swapchain *,
	                          const XrSwapchainImageAcquireInfo *,
	                          uint32_t *);

	XrResult (*wait_image)(struct oxr_logger *, struct oxr_swapchain *, const XrSwapchainImageWaitInfo *);

	XrResult (*release_image)(struct oxr_logger *, struct oxr_swapchain *, const XrSwapchainImageReleaseInfo *);
};

struct oxr_refcounted
{
	struct xrt_reference base;
	//! Destruction callback
	void (*destroy)(struct oxr_refcounted *);
};

/*!
 * Increase the reference count of @p orc.
 */
static inline void
oxr_refcounted_ref(struct oxr_refcounted *orc)
{
	xrt_reference_inc(&orc->base);
}

/*!
 * Decrease the reference count of @p orc, destroying it if it reaches 0.
 */
static inline void
oxr_refcounted_unref(struct oxr_refcounted *orc)
{
	if (xrt_reference_dec_and_is_zero(&orc->base)) {
		orc->destroy(orc);
	}
}

/*!
 * The reference-counted data of an action set.
 *
 * One or more sessions may still need this data after the application destroys
 * its XrActionSet handle, so this data is refcounted.
 *
 * @ingroup oxr_input
 *
 * @see oxr_action_set
 * @extends oxr_refcounted
 */
struct oxr_action_set_ref
{
	struct oxr_refcounted base;

	//! Application supplied name of this action.
	char name[XR_MAX_ACTION_SET_NAME_SIZE];

	/*!
	 * Has this action set even been attached to any session, marking it as
	 * immutable.
	 */
	bool ever_attached;

	//! Unique key for the session hashmap.
	uint32_t act_set_key;

	//! Application supplied action set priority.
	uint32_t priority;

	struct
	{
		struct u_hashset *name_store;
		struct u_hashset *loc_store;
	} actions;

	struct oxr_subaction_paths permitted_subaction_paths;
};

/*!
 * A group of actions.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * Note, however, that an action set must be "attached" to a session
 * ( @ref oxr_session ) to be used and not just configured.
 * The corresponding data is in @ref oxr_action_set_attachment.
 *
 * @ingroup oxr_input
 *
 * @obj{XrActionSet}
 * @extends oxr_handle_base
 */
struct oxr_action_set
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this action set.
	struct oxr_instance *inst;

	/*!
	 * The data for this action set that must live as long as any session we
	 * are attached to.
	 */
	struct oxr_action_set_ref *data;


	/*!
	 * Unique key for the session hashmap.
	 *
	 * Duplicated from oxr_action_set_ref::act_set_key for efficiency.
	 */
	uint32_t act_set_key;

	//! The item in the name hashset.
	struct u_hashset_item *name_item;

	//! The item in the localized hashset.
	struct u_hashset_item *loc_item;
};

/*!
 * The reference-counted data of an action.
 *
 * One or more sessions may still need this data after the application destroys
 * its XrAction handle, so this data is refcounted.
 *
 * @ingroup oxr_input
 *
 * @see oxr_action
 * @extends oxr_refcounted
 */
struct oxr_action_ref
{
	struct oxr_refcounted base;

	//! Application supplied name of this action.
	char name[XR_MAX_ACTION_NAME_SIZE];

	//! Unique key for the session hashmap.
	uint32_t act_key;

	//! Type this action was created with.
	XrActionType action_type;

	//! Which sub action paths that this action was created with.
	struct oxr_subaction_paths subaction_paths;
};

/*!
 * A single action.
 *
 * Parent type/handle is @ref oxr_action_set
 *
 * For actual usage, an action is attached to a session: the corresponding data
 * is in @ref oxr_action_attachment
 *
 * @ingroup oxr_input
 *
 * @obj{XrAction}
 * @extends oxr_handle_base
 */
struct oxr_action
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this action.
	struct oxr_action_set *act_set;

	//! The data for this action that must live as long as any session we
	//! are attached to.
	struct oxr_action_ref *data;

	/*!
	 * Unique key for the session hashmap.
	 *
	 * Duplicated from oxr_action_ref::act_key for efficiency.
	 */
	uint32_t act_key;

	//! The item in the name hashset.
	struct u_hashset_item *name_item;

	//! The item in the localized hashset.
	struct u_hashset_item *loc_item;
};

/*!
 * Debug object created by the client program.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * @obj{XrDebugUtilsMessengerEXT}
 */
struct oxr_debug_messenger
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this messenger.
	struct oxr_instance *inst;

	//! Severities to submit to this messenger
	XrDebugUtilsMessageSeverityFlagsEXT message_severities;

	//! Types to submit to this messenger
	XrDebugUtilsMessageTypeFlagsEXT message_types;

	//! Callback function
	PFN_xrDebugUtilsMessengerCallbackEXT user_callback;

	//! Opaque user data
	void *XR_MAY_ALIAS user_data;
};

struct oxr_hand_tracking_data_source
{
	//! xrt_device backing this hand tracker
	struct xrt_device *xdev;

	//! the input name associated with this hand tracker
	enum xrt_input_name input_name;
};

static inline int
oxr_hand_tracking_data_source_cmp(const void *p1, const void *p2)
{
	const struct oxr_hand_tracking_data_source *const *lhs_ptr =
	    (const struct oxr_hand_tracking_data_source *const *)p1;
	const struct oxr_hand_tracking_data_source *const *rhs_ptr =
	    (const struct oxr_hand_tracking_data_source *const *)p2;
	const struct oxr_hand_tracking_data_source *lhs = *lhs_ptr;
	const struct oxr_hand_tracking_data_source *rhs = *rhs_ptr;
	assert(lhs && rhs);
	if (rhs->input_name < lhs->input_name)
		return -1;
	if (rhs->input_name > lhs->input_name)
		return 1;
	return 0;
}

/*!
 * A hand tracker.
 *
 * Parent type/handle is @ref oxr_instance
 *
 *
 * @obj{XrHandTrackerEXT}
 * @extends oxr_handle_base
 */
struct oxr_hand_tracker
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this hand tracker.
	struct oxr_session *sess;

	struct oxr_hand_tracking_data_source unobstructed;
	struct oxr_hand_tracking_data_source conforming;

	/*!
	 * An ordered list of requested data-source from above options (@ref
	 * oxr_hand_tracker::[unobstructed|conforming]), ordered by
	 * @ref oxr_hand_tracker::input_name (see @ref oxr_hand_tracking_data_source_cmp)
	 *
	 * if OXR_HAVE_EXT_hand_tracking_data_source is not defined the list
	 * will contain refs to all the above options.
	 */
	const struct oxr_hand_tracking_data_source *requested_sources[2];
	uint32_t requested_sources_count;

	/*!
	 * Roles generation the data sources were last resolved against.
	 * The hand-tracking roles are dynamic (ADR-034 Amendment 3 — the
	 * source follows input-provider presence); when the session's
	 * cached roles outrun this, the joint-locate path re-resolves
	 * @ref unobstructed / @ref conforming before use.
	 */
	uint64_t roles_generation;

	XrHandEXT hand;
	XrHandJointSetEXT hand_joint_set;
};

/*!
 * (Re)bind @p hand_tracker's data-source devices from the dynamic
 * hand-tracking roles, if the roles generation moved. In oxr_api_session.c.
 */
void
oxr_hand_tracker_resolve_sources(struct oxr_logger *log, struct oxr_hand_tracker *hand_tracker);

#ifdef OXR_HAVE_FB_passthrough

struct oxr_passthrough
{
	struct oxr_handle_base handle;

	struct oxr_session *sess;

	XrPassthroughFlagsFB flags;

	bool paused;
};

struct oxr_passthrough_layer
{
	struct oxr_handle_base handle;

	struct oxr_session *sess;

	XrPassthroughFB passthrough;

	XrPassthroughFlagsFB flags;

	XrPassthroughLayerPurposeFB purpose;

	bool paused;

	XrPassthroughStyleFB style;
	XrPassthroughColorMapMonoToRgbaFB monoToRgba;
	XrPassthroughColorMapMonoToMonoFB monoToMono;
	XrPassthroughBrightnessContrastSaturationFB brightnessContrastSaturation;
};

XrResult
oxr_passthrough_create(struct oxr_logger *log,
                       struct oxr_session *sess,
                       const XrPassthroughCreateInfoFB *createInfo,
                       struct oxr_passthrough **out_passthrough);

XrResult
oxr_passthrough_layer_create(struct oxr_logger *log,
                             struct oxr_session *sess,
                             const XrPassthroughLayerCreateInfoFB *createInfo,
                             struct oxr_passthrough_layer **out_layer);

static inline XrPassthroughFB
oxr_passthrough_to_openxr(struct oxr_passthrough *passthrough)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrPassthroughFB, passthrough);
}

static inline XrPassthroughLayerFB
oxr_passthrough_layer_to_openxr(struct oxr_passthrough_layer *passthroughLayer)
{
	return XRT_CAST_PTR_TO_OXR_HANDLE(XrPassthroughLayerFB, passthroughLayer);
}

XrResult
oxr_event_push_XrEventDataPassthroughStateChangedFB(struct oxr_logger *log,
                                                    struct oxr_session *sess,
                                                    XrPassthroughStateChangedFlagsFB flags);

#endif // OXR_HAVE_FB_passthrough

#ifdef OXR_HAVE_HTC_facial_tracking
/*!
 * HTC specific Facial tracker.
 *
 * Parent type/handle is @ref oxr_instance
 *
 *
 * @obj{XrFacialTrackerHTC}
 * @extends oxr_handle_base
 */
struct oxr_facial_tracker_htc
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this face tracker.
	struct oxr_session *sess;

	//! xrt_device backing this face tracker
	struct xrt_device *xdev;

	//! Type of facial tracking, eyes or lips
	enum xrt_facial_tracking_type_htc facial_tracking_type;
};

XrResult
oxr_facial_tracker_htc_create(struct oxr_logger *log,
                              struct oxr_session *sess,
                              const XrFacialTrackerCreateInfoHTC *createInfo,
                              struct oxr_facial_tracker_htc **out_face_tracker_htc);

XrResult
oxr_get_facial_expressions_htc(struct oxr_logger *log,
                               struct oxr_facial_tracker_htc *facial_tracker_htc,
                               XrFacialExpressionsHTC *facialExpressions);
#endif

#ifdef OXR_HAVE_FB_body_tracking
/*!
 * FB specific Body tracker.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * @obj{XrBodyTrackerFB}
 * @extends oxr_handle_base
 */
struct oxr_body_tracker_fb
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this face tracker.
	struct oxr_session *sess;

	//! xrt_device backing this face tracker
	struct xrt_device *xdev;

	//! Type of the body joint set e.g. XR_FB_body_tracking or XR_META_body_tracking_full_body
	enum xrt_body_joint_set_type_fb joint_set_type;
};

XrResult
oxr_create_body_tracker_fb(struct oxr_logger *log,
                           struct oxr_session *sess,
                           const XrBodyTrackerCreateInfoFB *createInfo,
                           struct oxr_body_tracker_fb **out_body_tracker_fb);

XrResult
oxr_get_body_skeleton_fb(struct oxr_logger *log,
                         struct oxr_body_tracker_fb *body_tracker_fb,
                         XrBodySkeletonFB *skeleton);

XrResult
oxr_locate_body_joints_fb(struct oxr_logger *log,
                          struct oxr_body_tracker_fb *body_tracker_fb,
                          struct oxr_space *base_spc,
                          const XrBodyJointsLocateInfoFB *locateInfo,
                          XrBodyJointLocationsFB *locations);
#endif

#ifdef OXR_HAVE_FB_face_tracking2
/*!
 * FB specific Face tracker2.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * @obj{XrFaceTracker2FB}
 * @extends oxr_handle_base
 */
struct oxr_face_tracker2_fb
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this face tracker.
	struct oxr_session *sess;

	//! xrt_device backing this face tracker
	struct xrt_device *xdev;

	bool audio_enabled;
	bool visual_enabled;
};

XrResult
oxr_face_tracker2_fb_create(struct oxr_logger *log,
                            struct oxr_session *sess,
                            const XrFaceTrackerCreateInfo2FB *createInfo,
                            struct oxr_face_tracker2_fb **out_face_tracker2_fb);

XrResult
oxr_get_face_expression_weights2_fb(struct oxr_logger *log,
                                    struct oxr_face_tracker2_fb *face_tracker2_fb,
                                    const XrFaceExpressionInfo2FB *expression_info,
                                    XrFaceExpressionWeights2FB *expression_weights);
#endif

#ifdef OXR_HAVE_MNDX_xdev_space
/*!
 * Object that holds a list of the current @ref xrt_devices.
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrXDevList}
 * @extends oxr_handle_base
 */
struct oxr_xdev_list
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this @ref xrt_device list.
	struct oxr_session *sess;

	//! Monotonically increasing number.
	uint64_t generation_number;

	uint64_t ids[XRT_SYSTEM_MAX_DEVICES];
	struct xrt_device *xdevs[XRT_SYSTEM_MAX_DEVICES];
	enum xrt_input_name names[XRT_SYSTEM_MAX_DEVICES];

	//! Counts ids, names and xdevs.
	uint32_t device_count;
};
#endif // OXR_HAVE_MNDX_xdev_space

#ifdef OXR_HAVE_EXT_plane_detection
/*!
 * A Plane Detector.
 *
 * Parent type/handle is @ref oxr_session
 *
 *
 * @obj{XrPlaneDetectorEXT}
 * @extends oxr_handle_base
 */
struct oxr_plane_detector_ext
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this anchor.
	struct oxr_session *sess;

	//! Plane detector flags.
	enum xrt_plane_detector_flags_ext flags;

	//! The last known state of this plane detector.
	XrPlaneDetectionStateEXT state;

	//! Whether the last DONE plane detection has been retrieved from the xdev.
	bool retrieved;

	//! The device that this plane detector belongs to.
	struct xrt_device *xdev;

	//! Detected planes. xrt_plane_detector_locations_ext::relation is kept in xdev space and not updated.
	struct xrt_plane_detections_ext detections;

	//! Corresponds to xrt_plane_detections_ext::locations, but with OpenXR types and transformed into target space.
	//! Enables two call idiom.
	XrPlaneDetectorLocationEXT *xr_locations;

	//! A globally unique id for the current plane detection or 0, generated by the xrt_device.
	uint64_t detection_id;
};
#endif // OXR_HAVE_EXT_plane_detection

#ifdef OXR_HAVE_DXR_local_3d_zone
/*!
 * A local-3D-zone mask: a per-pixel scalar "3D-ness" channel the app authors
 * (whole window / rect list / freeform RT) and the compositor consumes for
 * masked 2D/3D composition. See docs/roadmap/unified-2d-3d-phase1-impl.md.
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrLocal3DZoneMaskDXR}
 * @extends oxr_handle_base
 */
struct oxr_local_3d_zone_ext
{
	//! Common structure for things referred to by OpenXR handles.
	struct oxr_handle_base handle;

	//! Owner of this mask.
	struct oxr_session *sess;

	//! Authored mask resolution in client-window pixels.
	uint32_t width;
	uint32_t height;

	//! Opaque per-mask state owned by the native compositor (GPU texture
	//! + views); created/destroyed via comp_*_zone_mask_create/_destroy.
	void *comp_mask;
};
#endif // OXR_HAVE_DXR_local_3d_zone

#ifdef OXR_HAVE_DXR_weave
//! Whether a session weaves its one implicit window or window objects (ADR-067).
enum oxr_weave_session_kind
{
	OXR_WEAVE_SESSION_UNDECIDED = 0,
	OXR_WEAVE_SESSION_IMPLICIT = 1,
	OXR_WEAVE_SESSION_WINDOWS = 2,
};

/*!
 * XR_DXR_weave v27: read a chained XrWeaveWindowSelectDXR and check it against
 * @p sess. For a call outside oxr_weave.c that may name a window.
 *
 * @param      next   The next chain to read.
 * @param[out] out_id The service's id of the window (0 = no select chained: the
 *                    implicit window, or the call's session-wide behaviour).
 *
 * @return XR_SUCCESS, XR_ERROR_VALIDATION_FAILURE for a select on a session
 *         without window objects, XR_ERROR_HANDLE_INVALID for a destroyed window
 *         or another session's.
 */
XrResult
oxr_weave_window_id_from_chain(struct oxr_logger *log, struct oxr_session *sess, const void *next, uint32_t *out_id);

/*!
 * XR_DXR_weave v27: xrLocateViews' way to @ref oxr_session_locate_views. A chained
 * select frames the views for that window; a bad one is refused before anything is
 * located. Decides nothing about the session's kind.
 */
XrResult
oxr_weave_window_locate_views(struct oxr_logger *log,
                              struct oxr_session *sess,
                              const XrViewLocateInfo *viewLocateInfo,
                              XrViewState *viewState,
                              uint32_t viewCapacityInput,
                              uint32_t *viewCountOutput,
                              XrView *views);

struct ipc_view_rig_info;
struct ipc_info_locate_views_rig;

/*!
 * XR_DXR_weave v27: how many views a locate for a weave window frames. That of the
 * display's 3D mode, whatever mode is active and whatever the lens does (ADR-028).
 * A session with windows cannot ask for a mode, so views that followed the mode
 * would keep it flat for good. @p active_view_count for a display without a 3D mode.
 */
uint32_t
oxr_weave_window_view_count(struct oxr_session *sess, uint32_t active_view_count);

/*!
 * The service's rig-aware locate for a session with its own compositor: for window
 * @p weave_window_id, or with 0 the session's, on the message used before v27. The
 * window is named on the message itself, so this neither selects a window nor waits
 * for the weave calls of another thread. For a window the forwarded view count is
 * @ref oxr_weave_window_view_count, not the active mode's.
 */
xrt_result_t
oxr_weave_window_locate_rig(struct oxr_session *sess,
                            uint32_t weave_window_id,
                            const struct ipc_view_rig_info *rig,
                            int64_t at_timestamp_ns,
                            uint32_t view_count,
                            struct ipc_info_locate_views_rig *out_info);

/*!
 * XR_DXR_weave v27: true when @p sess weaves window objects, so the areas they
 * declare are its only say over the panel. The display mode requests call this
 * and then do nothing (ADR-067 section 5.2). Logs that once per session.
 */
bool
oxr_weave_window_ignore_mode_request(struct oxr_session *sess, const char *function);

//! Free the session's window bookkeeping; its windows (children) are already gone.
void
oxr_weave_window_session_fini(struct oxr_session *sess);
#endif // OXR_HAVE_DXR_weave

#ifdef OXR_HAVE_DXR_lift
/*!
 * One XR_DXR_lift conversion stream (ADR-042). The conversion itself lives in
 * the service (d3d11_lift.cpp); this is the handle, the service-side id, and
 * the export latch for the stream's result texture + fence (the weave output
 * pattern: handed out on the first acquire and on every reallocation).
 *
 * Parent type/handle is @ref oxr_session
 *
 * @obj{XrLiftStreamDXR}
 * @extends oxr_handle_base
 */
struct oxr_lift_stream_dxr
{
	struct oxr_handle_base handle;
	struct oxr_session *sess;
	uint64_t id;   //!< service-side stream id
	uint32_t mode; //!< XRT_DP_LIFT_MODE_* (one bit)
	bool exported; //!< the caller holds the current export texture + fence
	bool depth_requested; //!< XR_DXR_lift v3: created with XrLiftDepthRequestDXR
	bool depth_exported;  //!< the caller holds the current depth texture + fence
	//! In-process session (ADR-049): the lift link generation the stream was
	//! created on. A stream of a dead generation died with that connection.
	uint32_t link_gen;
	//! The module's maxViews this stream validates viewCount against: latched
	//! from the session at create, refreshed at submit once the session has
	//! read a newer one (0 = unknown, the XR_LIFT_MAX_VIEWS_DXR ceiling).
	uint32_t max_views;
	bool v4;       //!< spec 4: created with XrLiftTaskStreamCreateInfoDXR
	uint32_t task; //!< spec 4: its XrLiftTaskDXR (0 = a spec-3 mode stream)
	bool export_cpu;   //!< spec 4: exportKind CPU (results read from a mapping)
	void *cpu_view;    //!< the mapped CPU export (valid until the next acquire)
	void *cpu_token;   //!< oxr_conv_cpu_map's token for cpu_view (POSIX mapping state)
	uint64_t cpu_bytes;
#ifndef XRT_OS_WINDOWS
	//! Step E: exportKind IOSURFACE / OPAQUE_FD (an XrLiftImageKindDXR; 0 = not a GPU export).
	uint32_t export_gpu_kind;
#endif
};

//! Spec 4: at most this often does xrPollEvent ask the service for lift events.
#define OXR_CONV_EVENT_POLL_NS (20ull * 1000ull * 1000ull)

/*!
 * Spec 4 (#2054): drain the conversion events of every session that opted in
 * (made a spec-4 call) into the instance queue. Called by xrPollEvent.
 */
XrResult
oxr_conv_poll_events(struct oxr_logger *log, struct oxr_instance *inst);

XrResult
oxr_event_push_XrEventDataLiftTaskStateChangedDXR(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  XrLiftTaskDXR task,
                                                  XrLiftTaskStateDXR state,
                                                  XrLiftTaskStateDXR previousState,
                                                  XrLiftFailureReasonDXR failureReason,
                                                  float progress);

XrResult
oxr_event_push_XrEventDataLiftProvidersChangedDXR(struct oxr_logger *log, struct oxr_session *sess);

/*!
 * Free an in-process session's lift-only service connection (ADR-049).
 * Called from the session's destroy, after its lift streams (children) are
 * gone. No-op for an IPC session or one that never used lift.
 */
void
oxr_lift_session_fini(struct oxr_session *sess);

/*!
 * ADR-053 (#2005) conv_hint_interest: a session of an instance that enabled
 * XR_DXR_lift tells the service once, at xrCreateSession, so the PrewarmOn =
 * interest policy can warm the conversion tasks before the first lift call.
 * IPC session: on its own connection. Eligible in-process session (ADR-049):
 * starts the lift-only link's background connect, which sends the hint once
 * connected. Never blocks, never fails the session.
 */
void
oxr_lift_session_hint_interest(struct oxr_session *sess);
#endif // OXR_HAVE_DXR_lift

#ifdef OXR_HAVE_DXR_stereo_camera
/*!
 * One XR_DXR_stereo_camera stream (ADR-043). The camera and its ring live in
 * the service (ipc_server_stereo_camera.c); this is the handle and the
 * service-side stream id, owned by the instance's IPC connection.
 *
 * Parent type/handle is @ref oxr_instance
 *
 * @obj{XrStereoCameraStreamDXR}
 * @extends oxr_handle_base
 */
struct oxr_stereo_camera_stream_dxr
{
	struct oxr_handle_base handle;
	struct oxr_instance *inst;
	uint64_t id;        //!< service-side stream id
	uint64_t camera_id; //!< service-side camera id
	bool started;
	//! Spec v9: created with transport AHARDWAREBUFFER.
	bool asked_hwbuf;
	//! Spec v9: what the last start got, learnt on the first acquire: 0 unknown, 1 granted, 2 shared memory.
	uint8_t hwbuf_state;
	//! Spec v10: created with transport D3D11_TEXTURE.
	bool asked_d3d11;
};

//! R3: drain the service's queued camera events into the instance queue (xrPollEvent).
XrResult
oxr_stereo_camera_poll_events(struct oxr_logger *log, struct oxr_instance *inst);

XrResult
oxr_event_push_XrEventDataStereoCameraStateChanged(struct oxr_logger *log,
                                                   struct oxr_instance *inst,
                                                   uint64_t cameraId,
                                                   XrStereoCameraStateDXR state);

XrResult
oxr_event_push_XrEventDataStereoCameraStreamEnded(struct oxr_logger *log,
                                                  struct oxr_instance *inst,
                                                  XrStereoCameraStreamDXR stream,
                                                  XrStereoCameraStreamEndReasonDXR reason);

XrResult
oxr_event_push_XrEventDataStereoCamerasChanged(struct oxr_logger *log, struct oxr_instance *inst);

//! Spec v8 §5.7.
XrResult
oxr_event_push_XrEventDataStereoCameraStillReady(struct oxr_logger *log,
                                                 struct oxr_instance *inst,
                                                 XrStereoCameraStreamDXR stream,
                                                 uint64_t requestId);

//! Spec v8 §5.7.
XrResult
oxr_event_push_XrEventDataStereoCameraStillFailed(struct oxr_logger *log,
                                                  struct oxr_instance *inst,
                                                  XrStereoCameraStreamDXR stream,
                                                  uint64_t requestId,
                                                  XrResult result);
#endif // OXR_HAVE_DXR_stereo_camera


#ifdef OXR_HAVE_DXR_desktop_control
//! Called from the desktop-control worker / consent thread (event queue is locked internally).
XrResult
oxr_event_push_XrEventDataDesktopControlStateChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrDesktopControlStateDXR state);

XrResult
oxr_event_push_XrEventDataDesktopActionCompleted(struct oxr_logger *log,
                                                 struct oxr_session *sess,
                                                 uint64_t actionId,
                                                 XrResult result,
                                                 const char *message);

//! Spec v2: the CAPTURE scope's state changed.
XrResult
oxr_event_push_XrEventDataDesktopCaptureStateChanged(struct oxr_logger *log,
                                                     struct oxr_session *sess,
                                                     XrDesktopControlStateDXR state);

//! Spec v2: a capture completed. @p frameTime is already an XrTime.
XrResult
oxr_event_push_XrEventDataDesktopCaptureCompleted(struct oxr_logger *log,
                                                  struct oxr_session *sess,
                                                  uint64_t captureId,
                                                  XrResult result,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  XrRect2Di sourceRect,
                                                  XrTime frameTime,
                                                  const char *message);

//! Session destroy: stop the worker, drop queued actions (no events). Before the event drain.
void
oxr_desktop_control_session_fini(struct oxr_session *sess);
#endif // OXR_HAVE_DXR_desktop_control

#ifdef OXR_HAVE_DXR_input_providers
//! Queue XrEventDataInputProvidersChangedDXR on @p inst (instance-scoped; any thread).
XrResult
oxr_event_push_XrEventDataInputProvidersChanged(struct oxr_logger *log,
                                                struct oxr_instance *inst,
                                                XrInputRoleFamilyFlagsDXR changed_families);
#endif // OXR_HAVE_DXR_input_providers

/*!
 * ADR-034 Amendment 5 (#2181): the roles this client resolves just moved from
 * @p old_roles to @p new_roles (xrSyncActions saw a newer generation). Raises
 * XrEventDataInputProvidersChangedDXR naming the families that moved, when the
 * app enabled XR_DXR_input_providers; a no-op otherwise (and when the very
 * first roles arrive — nothing "changed" for an app that never enumerated).
 * Called under `sys->sync_actions_mutex`; only queues an event.
 */
void
oxr_input_providers_roles_changed(struct oxr_logger *log,
                                  struct oxr_system *sys,
                                  const struct xrt_system_roles *old_roles,
                                  const struct xrt_system_roles *new_roles);


#ifdef OXR_HAVE_DXR_win32_window_binding
/*
 * XR_DXR_win32_window_binding v9 — texture target binding (ADR-060),
 * oxr_texture_target.c.
 */
//! The XrWin32TextureTargetBindingDXR chained on the window binding, or NULL.
const XrWin32TextureTargetBindingDXR *
oxr_texture_target_find_binding(const XrSessionCreateInfo *createInfo);
//! Spec §3 create-time valid usage (no-op without a binding).
XrResult
oxr_texture_target_verify_create(struct oxr_logger *log, const XrSessionCreateInfo *createInfo);
#if defined(XRT_HAVE_D3D11_NATIVE_COMPOSITOR) || defined(XRT_HAVE_D3D12_NATIVE_COMPOSITOR) ||        \
    defined(XRT_HAVE_VK_NATIVE_COMPOSITOR) || defined(XRT_HAVE_GL_NATIVE_COMPOSITOR)
struct comp_texture_target_info;
//! The compositor's create-time binding (zeroed = not bound when @p tb is NULL).
//! One fill for the native D3D11, D3D12 (#2382), Vulkan and GL (#2721) compositors.
void
oxr_texture_target_fill_info(struct oxr_system *sys,
                             const XrWin32TextureTargetBindingDXR *tb,
                             uint64_t bound_display_id,
                             struct comp_texture_target_info *out);
#endif
//! xrEndFrame: validate + forward this frame's XrWin32TextureTargetFrameDXR.
XrResult
oxr_texture_target_frame_end(struct oxr_logger *log, struct oxr_session *sess, const XrFrameEndInfo *frameEndInfo);
//! xrLocateViews: forward a chained XrWin32TextureTargetFrameDXR (frames this locate).
void
oxr_texture_target_locate(struct oxr_logger *log, struct oxr_session *sess, const XrViewLocateInfo *viewLocateInfo);
//! xrLocateViews returned: the next metrics read falls back to the xrEndFrame target.
void
oxr_texture_target_locate_end(struct oxr_session *sess);
//! After session creation: one WARN when a binding was given but nothing honours it.
void
oxr_texture_target_note_ignored(struct oxr_session *sess, const XrSessionCreateInfo *createInfo);
//! xrWaitFrame: fill a chained XrWin32TextureTargetStateDXR.
void
oxr_texture_target_wait(struct oxr_session *sess, XrFrameState *frameState);
//! xrGetSystemProperties: fill a chained XrSystemWin32TextureTargetPropertiesDXR.
void
oxr_texture_target_system_properties(struct oxr_system *sys, XrSystemProperties *properties);
#endif

#ifdef OXR_HAVE_EXT_user_presence
XrResult
oxr_event_push_XrEventDataUserPresenceChangedEXT(struct oxr_logger *log, struct oxr_session *sess, bool isUserPresent);
#endif // OXR_HAVE_EXT_user_presence

/*!
 * @}
 */


#ifdef __cplusplus
}
#endif
