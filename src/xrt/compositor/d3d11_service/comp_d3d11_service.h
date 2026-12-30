// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  D3D11 service compositor interface.
 * @author David Fattal
 * @ingroup comp_d3d11_service
 *
 * This compositor is designed for IPC/service mode where the compositor
 * runs in a separate process from the OpenXR application. It:
 * - Creates its own D3D11 device (not using the app's device)
 * - Imports swapchain images from clients via DXGI shared handles
 * - Uses KeyedMutex for cross-process synchronization
 * - Integrates with Leia SR for light field display output
 */

#pragma once

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_dp_lift.h"
#include "xrt/xrt_lift.h"

#ifdef __cplusplus
extern "C" {
#endif

struct u_system;
// Forward decls from ipc_protocol.h — full definition is included by callers.
struct ipc_capture_result;
struct ipc_workspace_chrome_layout;
struct ipc_workspace_reserved_keys;
struct ipc_file_picker_info;
struct ipc_file_picker_result_path;


/*!
 * @defgroup comp_d3d11_service D3D11 Service Compositor
 * @ingroup xrt
 *
 * D3D11-based compositor for Windows service mode (IPC).
 * Avoids Vulkan-D3D11 interop issues on Intel iGPUs by
 * using pure D3D11 throughout.
 */

/*!
 * Create the D3D11 service system compositor.
 *
 * This creates a compositor that runs in service mode with its own
 * D3D11 device, capable of importing swapchains from client processes
 * via DXGI shared handles.
 *
 * @param xdev The head device to render for.
 * @param xsysd System devices for qwerty input support (may be NULL).
 * @param usys System used to fan out session events (may be NULL).
 * @param panel_screen_left The head panel's origin as the active plug-in
 *        reported it (`xrt_plugin_display_info::display_screen_left`), 0 when
 *        unknown. `xrt_system_compositor_info::display_screen_left/top` is only
 *        filled after this returns, so the adapter selection and the
 *        output-device split, which run here, read the panel's monitor from
 *        this instead of from a desktop-origin zero.
 * @param panel_screen_top Same, top edge.
 * @param[out] out_xsysc Pointer to receive the system compositor.
 * @return XRT_SUCCESS on success.
 *
 * @ingroup comp_d3d11_service
 */
xrt_result_t
comp_d3d11_service_create_system(struct xrt_device *xdev,
                                 struct xrt_system_devices *xsysd,
                                 struct u_system *usys,
                                 int32_t panel_screen_left,
                                 int32_t panel_screen_top,
                                 struct xrt_system_compositor **out_xsysc);

/*!
 * Check if the given system compositor is a D3D11 service compositor.
 *
 * @param xsysc The system compositor to check.
 * @return true if this is a D3D11 service compositor.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_is_d3d11_service(struct xrt_system_compositor *xsysc);

/*!
 * Get predicted eye positions from the D3D11 service compositor's SR weaver.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param[out] out_left Left eye position in meters (x, y, z).
 * @param[out] out_right Right eye position in meters (x, y, z).
 * @return true if eye positions were obtained, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions(struct xrt_system_compositor *xsysc,
                                                struct xrt_vec3 *out_left,
                                                struct xrt_vec3 *out_right);

/*!
 * Get the full predicted eye-position struct from the active DP — N-view
 * positions plus `valid` and `is_tracking` (#441 Phase 2). The left/right
 * variant above is a thin wrapper over this.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param[out] out_eyes Full eye-position struct incl. is_tracking.
 * @return true if the DP produced positions (out_eyes->valid may still
 *         gate usability), false if no DP was available.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions_full(struct xrt_system_compositor *xsysc,
                                                     struct xrt_eye_positions *out_eyes);

/*!
 * Eye positions for a SPECIFIC client — resolves the DP from @p xc's own
 * compositor before falling back to the shared / last-rendering one.
 *
 * Prefer these over the xc-less variants above whenever the caller knows which
 * client is asking (e.g. ipc_try_get_sr_view_poses). Every client gets its own
 * DP at session-create, so this answers correctly for a client that never
 * renders a frame — a submit-only weave session, say. The xc-less variants can
 * only consult the compositor that rendered most recently, which for such a
 * client is some OTHER app or nothing at all (#625).
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param xc    The calling client's compositor; NULL to use the shared /
 *              last-rendering DP (identical to the variants above).
 * @param[out] out_eyes / out_left / out_right As the variants above.
 * @return true if a DP produced positions, false if none was available.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions_full_for_client(struct xrt_system_compositor *xsysc,
                                                                struct xrt_compositor *xc,
                                                                struct xrt_eye_positions *out_eyes);

/*!
 * @copydoc comp_d3d11_service_get_predicted_eye_positions_full_for_client
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions_for_client(struct xrt_system_compositor *xsysc,
                                                           struct xrt_compositor *xc,
                                                           struct xrt_vec3 *out_left,
                                                           struct xrt_vec3 *out_right);

/*!
 * Eye positions for a SPECIFIC client at a TARGET time (ADR-054 §4.1 /
 * N6 Part 1, #2144): the client's DP (resolved exactly as
 * @ref comp_d3d11_service_get_predicted_eye_positions_full_for_client) answers
 * through its own get_eye_positions_at slot when it has one (if that slot
 * fails, the ring of that DP's published answers — every query plus the
 * render thread's per-frame viewer publish — is read at @p target_ns,
 * clamped, never extrapolated). A DP WITHOUT the slot gets its "latest"
 * answer unchanged — today's behaviour.
 *
 * @param target_ns When the pixels will be seen (os_monotonic_get_ns clock);
 *                  0 = "latest" (the pre-N6 behaviour).
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions_full_for_client_at(struct xrt_system_compositor *xsysc,
                                                                  struct xrt_compositor *xc,
                                                                  int64_t target_ns,
                                                                  struct xrt_eye_positions *out_eyes);

/*!
 * @copydoc comp_d3d11_service_get_predicted_eye_positions_full_for_client_at
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_predicted_eye_positions_for_client_at(struct xrt_system_compositor *xsysc,
                                                             struct xrt_compositor *xc,
                                                             int64_t target_ns,
                                                             struct xrt_vec3 *out_left,
                                                             struct xrt_vec3 *out_right);

/*!
 * True while a weave present-owner is weave-idle released: it stopped
 * submitting, and the display processors were released on purpose. The panel
 * display processor answers every client's eye query, so those fail for that
 * reason for every client, and a locate can keep framing its client for the
 * nominal viewer instead of dropping its view rig.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_weave_idle_released(struct xrt_system_compositor *xsysc);

/*!
 * Get display dimensions from the D3D11 service compositor's SR weaver.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param[out] out_width_m Display width in meters.
 * @param[out] out_height_m Display height in meters.
 * @return true if dimensions were obtained, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_display_dimensions(struct xrt_system_compositor *xsysc,
                                           float *out_width_m,
                                           float *out_height_m);

/*!
 * Check if the compositor owns its window (not using session_target).
 *
 * When using XR_DXR_win32_window_binding, the app provides its own window and
 * the compositor doesn't create one. This affects head position handling:
 * - Session target (app window): App controls head position, no offset applied
 * - Own window (Monado window): Apply standing height offset for VR apps
 *
 * #964: answered PER CLIENT on the always-on pipeline — "the runtime owns this
 * client's window" is "its presenter is the service window". Pass the calling
 * client's compositor; NULL falls back to the most recently active one (the
 * pre-#964 behaviour).
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param xc    The calling client's compositor, or NULL.
 * @return true if compositor owns the window, false if using app's window.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_owns_window(struct xrt_system_compositor *xsysc, struct xrt_compositor *xc);

/*!
 * #1018: record the client process's OS-DERIVED pid on its compositor.
 *
 * The foreground-follows focus rule matches the OS foreground window against
 * the window each client PRESENTS through. An engine app breaks that: the Unity
 * provider binds a WS_POPUP overlay, while the user Alt-Tabs to Unity's main
 * game window — a HWND the runtime never sees. The pid lets the matcher fall
 * back to "any window of this client's process", so focus comes back.
 *
 * MUST be the server-derived peer pid (#954), never the client's own claim.
 * No-op unless @p xc is a D3D11 service compositor.
 */
void
comp_d3d11_service_compositor_set_client_pid(struct xrt_compositor *xc, long pid);

struct xrt_app_share_source_info;
struct xrt_app_share_frame_info;
struct xrt_plugin_stereo_camera_frame;

/*!
 * ADR-061: what the share tap knows about this client's session, for the enumeration.
 * @p out_last_commit_ns: os_monotonic, 0 = nothing committed yet.
 */
bool
comp_d3d11_service_share_query(struct xrt_compositor *xc,
                               struct xrt_app_share_source_info *io_info,
                               int64_t *out_last_commit_ns);

/*!
 * ADR-061: start tapping this client: side-by-side NV12, @p eye_w x @p eye_h per eye, at most
 * @p fps. The handle stays valid after the compositor is gone (waits then return WAIT_ERROR);
 * always pass it to @ref comp_d3d11_service_share_detach.
 */
xrt_result_t
comp_d3d11_service_share_attach(struct xrt_compositor *xc, uint32_t eye_w, uint32_t eye_h, float fps, void **out_tap);

/*!
 * ADR-061 arm 2: the adapter an in-process app's ring must be on to be opened here.
 * false = unknown.
 */
bool
comp_d3d11_service_share_link_adapter_luid(struct xrt_system_compositor *xsysc, uint8_t out_luid[XRT_LUID_SIZE]);

/*!
 * ADR-061 arm 2: open an in-process app's published ring. Takes ownership of every handle
 * (closed on failure too). @p eye_w x @p eye_h: the stream's per-eye extent.
 */
xrt_result_t
comp_d3d11_service_share_link_import(struct xrt_system_compositor *xsysc,
                                     const struct xrt_share_link_ring_desc *desc,
                                     const xrt_graphics_buffer_handle_t *textures,
                                     uint32_t texture_count,
                                     xrt_graphics_sync_handle_t fence,
                                     uint32_t eye_w,
                                     uint32_t eye_h,
                                     void **out_import);

/*!
 * ADR-061 arm 2: queue the conversion of one ring slot (a GPU-side wait on its fence) and hand
 * back the newest FINISHED one: XRT_PLUGIN_STEREO_CAMERA_WAIT_OK, or WAIT_TIMEOUT when none is
 * yet. Never blocks on the app. The planes stay valid until the next call.
 */
uint32_t
comp_d3d11_service_share_link_convert(void *import,
                                      const struct xrt_share_link_frame *frame,
                                      struct xrt_plugin_stereo_camera_frame *out_frame,
                                      struct xrt_app_share_frame_info *out_info);

//! ADR-061 arm 2: close an imported ring; @p import is freed.
void
comp_d3d11_service_share_link_unimport(void *import);

/*!
 * ADR-061: the next tapped frame (XRT_PLUGIN_STEREO_CAMERA_WAIT_*). The planes stay valid until
 * the next wait.
 */
uint32_t
comp_d3d11_service_share_wait_frame(void *tap,
                                    int64_t timeout_ns,
                                    struct xrt_plugin_stereo_camera_frame *out_frame,
                                    struct xrt_app_share_frame_info *out_info);

//! ADR-061: stop tapping; @p tap is freed.
void
comp_d3d11_service_share_detach(void *tap);

/*!
 * Get window metrics from the active D3D11 service compositor.
 *
 * Returns window physical dimensions and center offset from display center,
 * used for window-relative Kooima projection in the IPC path.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param[out] out_metrics Filled with window dimensions and center offset.
 * @return true if window metrics were obtained, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_window_metrics(struct xrt_system_compositor *xsysc,
                                       struct xrt_window_metrics *out_metrics);

/*!
 * Set a client's virtual window pose and dimensions.
 *
 * Updates the window position, orientation, and size for the given client
 * compositor. The multi-compositor will recompute the pixel rect and trigger
 * a deferred HWND resize on the next render frame.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param xc The client's compositor (used to find the multi-comp slot).
 * @param pose Window pose in display space (meters from display center).
 * @param width_m Window physical width in meters.
 * @param height_m Window physical height in meters.
 * @return true if the pose was applied, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_set_client_window_pose(struct xrt_system_compositor *xsysc,
                                           struct xrt_compositor *xc,
                                           const struct xrt_pose *pose,
                                           float width_m,
                                           float height_m);

/*!
 * Get per-client virtual window metrics for Kooima projection.
 *
 * Returns window dimensions and center offset based on the client's virtual
 * window pose, not the physical HWND position. Used by the IPC view pose
 * computation to produce correct per-client Kooima projections.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param xc The client's compositor (used to find the multi-comp slot).
 * @param[out] out_metrics Filled with virtual window dimensions and center offset.
 * @return true if metrics were obtained, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_client_window_metrics(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              struct xrt_window_metrics *out_metrics);

/*!
 * Window metrics from the client's REAL HWND (XR_DXR_win32_window_binding,
 * carried in xrt_session_info) — for non-workspace IPC clients, which have
 * no virtual-window slot. Used by the XR_DXR_view_rig IPC path (#396 W7) so
 * rig math runs window-scoped like the in-process path; same math as
 * comp_d3d11_compositor_get_window_metrics.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @param xc The client's compositor (holds the app HWND).
 * @param[out] out_metrics Filled with real window dimensions and center offset.
 * @return true if metrics were obtained, false otherwise.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_client_app_window_metrics(struct xrt_system_compositor *xsysc,
                                                  struct xrt_compositor *xc,
                                                  struct xrt_window_metrics *out_metrics);

struct xrt_screen_list;
struct xrt_segment_metrics;
struct xrt_segment_view_routing;
struct ipc_workspace_screen_list;
struct ipc_workspace_window_placement;
struct xrt_status_workspace;

/*!
 * The workspace on N screens (ADR-052): rebuild the workspace's screen set from
 * the service's screen registry. Called by the IPC server on workspace
 * activation (@p activation true: the new controller starts un-opted-in to
 * SCREENS_CHANGED), on every display re-probe and before every enumeration.
 * The set's generation moves only when it really changed; a change wakes an
 * opted-in controller.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_workspace_update_screens(struct xrt_system_compositor *xsysc,
                                            const struct xrt_screen_list *list,
                                            bool activation);

/*!
 * The workspace's screens in `workspace_enumerate_screens` form (presenter
 * modes filled live). @p opt_in marks the controller as having seen this
 * generation and subscribes it to SCREENS_CHANGED.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_workspace_get_screens(struct xrt_system_compositor *xsysc,
                                         bool opt_in,
                                         struct ipc_workspace_screen_list *out);

/*!
 * xrSetWorkspaceClientWindowPlacementDXR: place a window in any workspace
 * screen's display space. Addressed by compositor (@p xc) or, when @p xc is
 * NULL, by slot (the 1000+slot form). Returns XRT_ERROR_INPUT_UNSUPPORTED for
 * a screen id that is not a workspace screen.
 *
 * @ingroup comp_d3d11_service
 */
xrt_result_t
comp_d3d11_service_workspace_set_window_placement(struct xrt_system_compositor *xsysc,
                                                  struct xrt_compositor *xc,
                                                  int slot_index,
                                                  const struct ipc_workspace_window_placement *placement);

/*!
 * xrGetWorkspaceClientWindowPlacementDXR: the placement in its anchor
 * screen's space (screen_id = the anchor, never 0 while the set is known).
 *
 * @ingroup comp_d3d11_service
 */
xrt_result_t
comp_d3d11_service_workspace_get_window_placement(struct xrt_system_compositor *xsysc,
                                                  struct xrt_compositor *xc,
                                                  int slot_index,
                                                  struct ipc_workspace_window_placement *out);

/*!
 * Display status (ADR-051): fill the presenter screens of the workspace block.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_workspace_get_status(struct xrt_system_compositor *xsysc, struct xrt_status_workspace *ws);

/*!
 * Multi-screen M6 over IPC (ADR-047 Amendment 3): enable per-screen weaving of
 * this client's window. The IPC server passes the SERVICE's screen list (its
 * own instance's `enumerate_displays`) and the session's
 * `XrSessionDisplayBindingDXR` pin (0 = none; a pinned session is never
 * segmented). The render thread builds the client's segment manager from it
 * on its next direct weave; a client that never calls this is never
 * segmented.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_set_client_segment_screens(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              const struct xrt_screen_list *list,
                                              uint64_t pinned_display_id);

/*!
 * ADR-060 R2: the IPC server OFFERS a present-owner the screen list at
 * `weave_bind_window` (from its own instance's `enumerate_displays`). Inert
 * unless the client's weave DP is windowless
 * (XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN): only then does it become the
 * client's segment list (pin 0), so the runtime cuts the window per screen
 * where the vendor's own 2D-region logic no longer runs. A client that enabled
 * segments itself keeps its own list and pin.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_weave_offer_screens(struct xrt_system_compositor *xsysc,
                                       struct xrt_compositor *xc,
                                       const struct xrt_screen_list *list);

/*!
 * Display dashboard phase 7: the screen registry was re-resolved (a display
 * re-probe — after a per-screen DP preference changed, or a monitor was
 * plugged, unplugged or moved: WM_DISPLAYCHANGE feeds the same worker). For
 * every client that enabled segments, the client's manager is rebuilt from
 * @p list on its next weave — the old segment DPs are released and the
 * lifecycle's hysteresis makes each again from its screen's (new) registry
 * entry — when a screen's plug-in changed, or (#2218 #9) a screen joined or
 * left the registry, or moved / resized / changed role. The client's primary
 * (system-default) screen keeps the registry entry its session started with —
 * the session's own DP never swaps live — so a claimant change there only
 * applies to the next session. A list identical in membership, geometry and
 * claimants is a no-op.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_refresh_segment_screens(struct xrt_system_compositor *xsysc, const struct xrt_screen_list *list);

/*!
 * Multi-screen M3 over IPC: the segment table the last direct weave of this
 * client took (count 0 = one view set), with every segment's eyes predicted
 * now — the primary screen's from the panel DP, the others from their segment
 * DPs. What the client's `xrLocateViews` frames per-segment views from.
 *
 * For a WORKSPACE tile of a workspace presenting on several screens (ADR-052
 * D2) the table is instead cut from the tile's placement when its window
 * straddles presenters (each part with its presenter's eyes), and is empty
 * otherwise — the direct pipeline's table never applies to a tile.
 *
 * @return true when the window is woven per segment.
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_client_segment_metrics(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              struct xrt_segment_metrics *out);

/*!
 * ADR-047 Amendment 7: do the display processors presenting for @p xc on
 * screens OTHER than its own (primary) one see a viewer?
 *
 * Counted: the direct pipeline's live segment DPs (table fresh within the
 * publish window), the present-owner weave's segment DPs (eyes as its last
 * submit predicted them), and, for a placed tile of a multi-presenter
 * workspace, EVERY secondary workspace presenter (not only those its
 * footprint touches: a viewer seen by any panel keeps every tile tracked).
 * Each screen counts once. With @p xc NULL (a
 * compositor-less session, the system status) every one of those across the
 * service, plus every secondary workspace presenter.
 *
 * Eyes are never changed by this; the caller ORs the boolean into its own
 * (util/u_tracking_any.h). Takes clients_mutex, per-client seg_mutex and
 * ws_presenters_lock, never render_mutex.
 *
 * @param[out] out_count          Other screens whose DP answered (0 = none presents).
 * @param[out] out_tracked_screen First such screen that sees a viewer (0 = none); may be NULL.
 * @return true when any of them sees a viewer.
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_other_screens_tracking(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              uint32_t *out_count,
                                              uint64_t *out_tracked_screen);

/*!
 * ADR-052 D2 — the screen a workspace tile's ONE view set is framed from, when
 * that is not the primary: the window wholly on a secondary presenter, or
 * (straddling, for a locate that keeps one view set) mostly on one. Fills the
 * window metrics in THAT screen's display space (the placement mapped through
 * desktop pixels; z and orientation unchanged), that screen's predicted eyes
 * in its own display space (its presenter DP's; its nominal viewer when the
 * DP gives none) and its nominal viewer — the inputs
 * `ipc_try_get_sr_view_poses` frames the window-relative Kooima from.
 *
 * @return false — the outputs are not to be read — when the client is not a placed
 *         tile of a multi-presenter workspace, or its window is framed from
 *         the primary (today's path, unchanged).
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_client_workspace_view_frame(struct xrt_system_compositor *xsysc,
                                                   struct xrt_compositor *xc,
                                                   struct xrt_window_metrics *out_wm,
                                                   struct xrt_eye_positions *out_eyes,
                                                   struct xrt_vec3 *out_nominal);

/*!
 * Multi-screen M3 over IPC: where each segment's views are in the client's
 * next projection layer (what its last splitting `xrLocateViews` handed out;
 * count 0 = unrouted). Sent change-only, ahead of the commit it applies to.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_set_client_view_routing(struct xrt_system_compositor *xsysc,
                                           struct xrt_compositor *xc,
                                           const struct xrt_segment_view_routing *routing);

/*!
 * XR_DXR_cursor_depth v5 over IPC (ADR-046 Phase 4): client @p xc's runtime-
 * drawn cursor request for the commit that follows. A direct client's cursor is
 * drawn into its atlas at that commit; under the shell the workspace cursor is
 * lifted onto the window instead. @p out answers the PREVIOUS request (#1952).
 *
 * @ingroup comp_d3d11_service
 */
struct ipc_cursor_draw_request;
struct ipc_cursor_draw_outcome;

void
comp_d3d11_service_set_cursor_draw_request(struct xrt_compositor *xc,
                                           const struct ipc_cursor_draw_request *req,
                                           struct ipc_cursor_draw_outcome *out);

/*!
 * XR_DXR_cursor_depth v7 over IPC (ADR-046 Amendment 3 point 6): client @p xc's
 * measured-disparity request for the commit that follows. That commit copies a
 * cursor-sized patch of the two outermost views of its first projection layer;
 * the copy is read back without waiting and block-matched by the shared
 * u_cursor_measure_run(). @p out is the newest finished measurement (valid = 0
 * until one has come back).
 *
 * @ingroup comp_d3d11_service
 */
struct ipc_cursor_measure_request;
struct ipc_cursor_measure_result;

void
comp_d3d11_service_set_cursor_measure_request(struct xrt_compositor *xc,
                                              const struct ipc_cursor_measure_request *req,
                                              struct ipc_cursor_measure_result *out);

/*!
 * Check if the compositor's window is still valid (not closed by user).
 *
 * This should be checked periodically by the IPC server to detect when
 * the user closes the Monado window (ESC, close button, etc.) so the
 * service can be shut down gracefully.
 *
 * @param xsysc The system compositor (must be D3D11 service compositor).
 * @return true if window is valid, false if closed or no window exists.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_window_is_valid(struct xrt_system_compositor *xsysc);

/*!
 * Set visibility (minimize/un-minimize) for a client's window in the multi-compositor.
 */
bool
comp_d3d11_service_set_client_visibility(struct xrt_system_compositor *xsysc,
                                          struct xrt_compositor *xc,
                                          bool visible);

/*!
 * Set per-client xrWaitFrame return-rate cap in Hz (spec_version 14,
 * xrSetWorkspaceClientFrameRateCapDXR). 0.0f = uncapped (native refresh).
 * Pure mechanism — the workspace controller decides which clients get
 * which cadence. Applied by compositor_predict_frame via the IPC client's
 * client-side u_wait_until; in-process callers (bridge/WebXR) are not
 * affected.
 */
bool
comp_d3d11_service_set_client_frame_rate_cap(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              float max_fps);

/*!
 * Get the current window pose and dimensions for a client in the multi-compositor.
 */
bool
comp_d3d11_service_get_client_window_pose(struct xrt_system_compositor *xsysc,
                                           struct xrt_compositor *xc,
                                           struct xrt_pose *out_pose,
                                           float *out_width_m,
                                           float *out_height_m);

/*!
 * @name Capture client management (Phase 4A)
 * @{
 */

/*!
 * Add a 2D window capture client to the multi-compositor.
 *
 * Starts Windows.Graphics.Capture for the given HWND and assigns a slot.
 * The captured window is displayed as a mono textured quad with spatial parallax.
 *
 * @param xsysc      The system compositor (must be D3D11 service in workspace mode).
 * @param hwnd_value  Window handle as uint64_t (cast from HWND).
 * @param name        Display name for the captured window (may be NULL).
 * @return Slot index (0-7) on success, -1 on failure.
 *
 * @ingroup comp_d3d11_service
 */
int
comp_d3d11_service_add_capture_client(struct xrt_system_compositor *xsysc,
                                       uint64_t hwnd_value,
                                       const char *name);

/*!
 * Remove a capture client from the multi-compositor.
 *
 * Stops capture and removes the slot.
 *
 * @param xsysc       The system compositor.
 * @param slot_index   Slot index returned by comp_d3d11_service_add_capture_client().
 * @return true on success, false if slot invalid or not a capture client.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_remove_capture_client(struct xrt_system_compositor *xsysc,
                                          int slot_index);

/*!
 * Set window pose for a capture client by slot index.
 *
 * @param xsysc       The system compositor.
 * @param slot_index   Slot index.
 * @param pose         Window pose in display space.
 * @param width_m      Window width in meters.
 * @param height_m     Window height in meters.
 * @return true on success.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_set_capture_client_window_pose(struct xrt_system_compositor *xsysc,
                                                    int slot_index,
                                                    const struct xrt_pose *pose,
                                                    float width_m,
                                                    float height_m);

/*!
 * Get window pose for a capture client by slot index.
 *
 * @param xsysc        The system compositor.
 * @param slot_index    Slot index.
 * @param[out] out_pose Window pose.
 * @param[out] out_width_m Window width in meters.
 * @param[out] out_height_m Window height in meters.
 * @return true on success.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_capture_client_window_pose(struct xrt_system_compositor *xsysc,
                                                    int slot_index,
                                                    struct xrt_pose *out_pose,
                                                    float *out_width_m,
                                                    float *out_height_m);

/*!
 * Set visibility (minimize/un-minimize) for a client by slot index.
 *
 * Slot-addressed counterpart of comp_d3d11_service_set_client_visibility —
 * same semantics (`minimized` composite gate + focus-clear on hiding the
 * focused slot), but addressed by slot so the IPC layer's 1000+slot id form
 * (capture clients have no canonical id) can route here. Type-agnostic,
 * like comp_d3d11_service_set_capture_client_window_pose.
 *
 * @param xsysc       The system compositor.
 * @param slot_index   Slot index.
 * @param visible      false = minimized (hidden from composite), true = shown.
 * @return true on success.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_set_capture_client_visibility(struct xrt_system_compositor *xsysc,
                                                  int slot_index,
                                                  bool visible);

/*!
 * Introspect a CAPTURE client slot for xrGetWorkspaceClientInfoDXR.
 *
 * Capture clients have no IPC client_state to read, but enumerate hands out
 * their 1000+slot ids, so the controller must be able to introspect them.
 * Fills the captured window's title (`app_name`), owning process id (via
 * GetWindowThreadProcessId on the captured HWND), workspace visibility
 * (!minimized) and focus (slot == focused_slot).
 *
 * @return true on success; false if the slot is inactive or not a capture
 *         client (OpenXR clients resolve through the canonical-id path).
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_capture_client_info(struct xrt_system_compositor *xsysc,
                                            int slot_index,
                                            char *out_name,
                                            size_t name_cap,
                                            uint32_t *out_pid,
                                            bool *out_visible,
                                            bool *out_focused);

/*!
 * Eagerly create the workspace compositor window (for empty workspace startup).
 * Called after workspace_activate when no clients are connected yet, so the
 * window exists to receive Ctrl+O app launch requests.
 */
bool
comp_d3d11_service_ensure_workspace_window(struct xrt_system_compositor *xsysc);

/*!
 * Deactivate the workspace: stop captures and restore 2D windows, suspend
 * multi-compositor (hide window, release DP, stop render loop).
 * Called by ipc_handle_workspace_deactivate().
 *
 * @param xsysc The system compositor (must be D3D11 service in workspace mode).
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_deactivate_workspace(struct xrt_system_compositor *xsysc);

/*!
 * #2416: the workspace controller's connection was lost without an orderly
 * workspace_deactivate (crash, forced kill). Call AFTER
 * comp_d3d11_service_deactivate_workspace(): re-runs the #814 teardown
 * failsafe — which skipped itself while the dying controller's compositor was
 * torn down, because the workspace was still active then — and requests
 * hardware 2D through the ADR-028 hardware-only channel when the panel is in 3D
 * and no survivor wants it (same survivor rules as the orderly exit). No-op
 * while a live bridge relay owns the mode, or if the workspace is active again.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_workspace_controller_lost(struct xrt_system_compositor *xsysc);

/*!
 * Grab or release all user input for the workspace controller (modal input
 * grab — XR_DXR_spatial_workspace spec_version 18). While grabbed, the
 * compositor window stops forwarding keyboard / mouse-button / scroll input to
 * the focused app and routes it all to the controller via the public event
 * ring. Called by ipc_handle_workspace_set_input_grab() in response to
 * xrSetWorkspaceInputGrabDXR — the controller grabs while a modal UI it owns
 * (e.g. the launcher band) is up and releases on dismiss.
 *
 * No-op if the workspace is not currently active.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_set_input_grab(struct xrt_system_compositor *xsysc, bool grab);

/*!
 * Phase 8: capture the current pre-weave combined atlas to disk. Writes a
 * PNG of the full multi-view atlas (cropped to the active region in non-
 * legacy sessions) and fills @p out_result with metadata for the workspace controller's
 * sidecar JSON file.
 *
 * The runtime appends @c "_atlas.png" to @p path_prefix. Caller owns the
 * prefix string and the result struct.
 *
 * Must be called while the multi-compositor render mutex is held by this
 * thread, OR from a thread that does not hold the lock (this function takes
 * the lock itself).
 *
 * @param xsysc       The system compositor (must be D3D11 service).
 * @param path_prefix Filename prefix without extension.
 * @param flags       Bitmask of IPC_CAPTURE_FLAG_* views to write.
 * @param out_result  Filled with capture metadata. May not be NULL.
 * @return true if at least one view was successfully written.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_capture_frame(struct xrt_system_compositor *xsysc,
                                 const char *path_prefix,
                                 uint32_t flags,
                                 struct ipc_capture_result *out_result);

/*!
 * #1810: @ref comp_d3d11_service_capture_frame for ONE client's compositor.
 *
 * With @p xc non-NULL, @c IPC_CAPTURE_FLAG_PROJECTION_ONLY reads THAT client's
 * per-client atlas (its content-sized DP-input crop, else its full atlas) instead
 * of whichever compositor last rendered (`sys->active_compositor`), so a
 * standalone IPC app capturing itself gets its own pixels even with other clients
 * running. NULL @p xc is exactly @ref comp_d3d11_service_capture_frame.
 *
 * @p xc must stay alive for the call: pass the CALLING client's own compositor
 * from its own IPC thread (compositor teardown runs on that same thread), or a
 * compositor the caller otherwise holds under render_mutex.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_capture_frame_for_client(struct xrt_system_compositor *xsysc,
                                            struct xrt_compositor *xc,
                                            const char *path_prefix,
                                            uint32_t flags,
                                            struct ipc_capture_result *out_result);

/*!
 * Service a pending MCP capture_frame request. Delegates to
 * comp_d3d11_service_capture_frame for the atlas, then writes
 * {base}_windows.json with per-slot bbox metadata.
 *
 * Called from multi_compositor_render just before Present.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_poll_mcp_capture(struct xrt_system_compositor *xsysc);

/*!
 * Per-frame cursor depth, pushed by the workspace controller
 * (XR_DXR_spatial_workspace spec_version 22).
 *
 * As of spec_version 22 the runtime no longer raycasts to find the depth of
 * the window under the cursor; the controller owns the eye→cursor hit-test and
 * pushes the resulting depth here each frame. The compositor caches it and
 * feeds @p hit_z_m into the cursor sprite's per-eye disparity, and uses
 * @p over_window to dim the cursor over windows. Cursor screen position stays
 * runtime-owned (OS cursor). Called by ipc_handle_workspace_set_cursor_depth()
 * in response to xrSetWorkspaceCursorDepthDXR.
 *
 * No-op if the workspace is not currently active.
 *
 * @param xsysc       The system compositor (must be D3D11 service).
 * @param hit_z_m     Ray-plane depth under the cursor in meters (0 = panel plane).
 * @param over_window true when the cursor is over a window.
 * @param dim_factor  (spec 23) over-window cursor body alpha [0,1]; 1 = no dim.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_workspace_set_cursor_depth(struct xrt_system_compositor *xsysc,
                                              float hit_z_m,
                                              bool over_window,
                                              float dim_factor);

/*!
 * Phase 2.D: drain the workspace public-event ring, enriching POINTER events
 * with hit-test (clientId / region / UV). KEY and SCROLL events pass through.
 * Up to @p capacity events are written into @p out_batch (max
 * IPC_WORKSPACE_INPUT_EVENT_BATCH_MAX). Caller passes the batch struct
 * directly because the IPC handler already has it.
 *
 * @param xsysc      The system compositor.
 * @param capacity   Max events the caller can accept (clamped to batch max).
 * @param out_batch  The batch to populate (count + events array).
 * @return true on success (including zero events); false only on usage error.
 */
struct ipc_workspace_input_event_batch;
bool
comp_d3d11_service_workspace_drain_input_events(struct xrt_system_compositor *xsysc,
                                                 uint32_t capacity,
                                                 struct ipc_workspace_input_event_batch *out_batch);

/*!
 * Phase 2.D: set the workspace pointer-capture flag. While enabled the WndProc
 * does not filter out-of-content button-up events from the public ring.
 *
 * @return true on success; false if @p xsysc is invalid.
 */
bool
comp_d3d11_service_workspace_pointer_capture_set(struct xrt_system_compositor *xsysc,
                                                  bool enabled,
                                                  uint32_t button);

/*!
 * Phase 2.K: ask the runtime to close a specific workspace client. For OpenXR
 * clients the runtime emits XRT_SESSION_EVENT_EXIT_REQUEST so the client exits
 * cleanly; for capture clients the runtime tears down the capture immediately.
 *
 * Capture-client convenience: client_id >= 1000 is treated as slot
 * (client_id - 1000). For OpenXR clients use the slot resolved via
 * comp_d3d11_service_workspace_find_slot_by_xc + the _by_slot helper below.
 *
 * @return XRT_SUCCESS on success;
 *         XRT_ERROR_IPC_FAILURE if @p xsysc is invalid or the client is unknown.
 */
xrt_result_t
comp_d3d11_service_workspace_request_client_exit(struct xrt_system_compositor *xsysc, uint32_t client_id);

/*!
 * Phase 2.K: ask the runtime to toggle fullscreen for a specific workspace
 * client. Mirrors the runtime's built-in F11 shortcut, but targeted at any
 * client. Same client_id encoding as request_client_exit.
 *
 * @return XRT_SUCCESS on success;
 *         XRT_ERROR_IPC_FAILURE if @p xsysc is invalid or the client is unknown.
 */
xrt_result_t
comp_d3d11_service_workspace_request_client_fullscreen(struct xrt_system_compositor *xsysc,
                                                       uint32_t client_id,
                                                       bool fullscreen);

/*!
 * Phase 2.K: slot-form of request_client_exit. The IPC handler resolves
 * OpenXR client_ids to slots via find_slot_by_xc and calls this directly.
 */
xrt_result_t
comp_d3d11_service_workspace_request_exit_by_slot(struct xrt_system_compositor *xsysc, int slot);

/*!
 * Phase 2.K: slot-form of request_client_fullscreen.
 */
xrt_result_t
comp_d3d11_service_workspace_request_fullscreen_by_slot(struct xrt_system_compositor *xsysc,
                                                        int slot,
                                                        bool fullscreen);

/*!
 * Phase 2.K: resolve the multi-compositor slot bound to an xrt_compositor.
 * Returns -1 on miss. Used by the IPC handler to translate OpenXR client_ids
 * (looked up via the IPC thread table) to slot indices for the request_*_by_slot
 * helpers.
 */
int
comp_d3d11_service_workspace_find_slot_by_xc(struct xrt_system_compositor *xsysc, struct xrt_compositor *xc);

/*!
 * Report the WORKSPACE visibility + focus state of the slot bound to @p xc.
 * out_visible is !minimized (the compositor's workspace-minimize flag), NOT
 * the IPC session-visible state. out_focused is (slot == focused_slot). Used
 * by ipc_handle_workspace_get_client_info so the controller's
 * XrWorkspaceClientInfoDXR.isVisible / isFocused reflect workspace state — the
 * shell's auto-focus must skip minimized windows, which session_visible does
 * not capture. Returns false on miss (unknown xc); outputs untouched then.
 */
bool
comp_d3d11_service_workspace_get_client_state(struct xrt_system_compositor *xsysc,
                                              struct xrt_compositor *xc,
                                              bool *out_visible,
                                              bool *out_focused);

/*!
 * Phase 2.C: register a controller-minted swapchain as the chrome image for
 * a workspace slot. The runtime keeps a strong ref to @p chrome_xsc and
 * composites its first image every render at the pose previously set via
 * comp_d3d11_service_workspace_set_chrome_layout_by_slot (or as a placeholder
 * until layout lands).
 *
 * The IPC handler resolves the controller-supplied (client_id, swapchain_id)
 * pair to (slot, xrt_swapchain*) before calling — same pattern as
 * comp_d3d11_service_set_client_window_pose's IPC-side resolution.
 *
 * @return XRT_SUCCESS on success;
 *         XRT_ERROR_IPC_FAILURE if @p xsysc is invalid, slot is out of range,
 *         or the swapchain is not a d3d11_service_swapchain.
 *
 * @ingroup comp_d3d11_service
 */
xrt_result_t
comp_d3d11_service_workspace_register_chrome_swapchain_by_slot(struct xrt_system_compositor *xsysc,
                                                               int slot,
                                                               uint32_t client_id,
                                                               uint32_t swapchain_id,
                                                               struct xrt_swapchain *chrome_xsc);

/*!
 * Phase 2.C: drop the chrome registration for whichever slot owns the
 * controller-side @p swapchain_id. Idempotent — no-op if no slot has it.
 */
xrt_result_t
comp_d3d11_service_workspace_unregister_chrome_swapchain(struct xrt_system_compositor *xsysc,
                                                         uint32_t swapchain_id);

/*!
 * Phase 2.C: set / update the chrome quad layout for the slot. Layout is
 * cached and re-applied every render. Stored even if the slot has no chrome
 * swapchain registered yet — the layout takes effect when one is later
 * registered.
 */
xrt_result_t
comp_d3d11_service_workspace_set_chrome_layout_by_slot(struct xrt_system_compositor *xsysc,
                                                       int slot,
                                                       const struct ipc_workspace_chrome_layout *layout);

/*!
 * spec_version 12: per-frame pose-only update for a previously-laid-out chrome
 * layer. Cheaper than set_chrome_layout (one ~32-byte XrPosef, no region
 * array). Used for fast-moving chrome — cursor sprite, focus-ring animation,
 * gaze-tracked tooltips. Overwrites only chrome_pose_in_client; all other
 * cached layout fields stay as last set.
 *
 * Idempotent if the slot has no chrome layout yet — the pose is recorded and
 * the controller's next set_chrome_layout_by_slot inherits it.
 */
xrt_result_t
comp_d3d11_service_workspace_update_chrome_layer_pose_by_slot(struct xrt_system_compositor *xsysc,
                                                              int slot,
                                                              const struct xrt_pose *pose_in_client);

/*!
 * spec_version 13: set the active controller-pushed cursor source. The
 * caller (IPC handler) resolves the controller-side swapchain id to an
 * xrt_swapchain*; this stashes the borrowed ref + cursor params on the
 * service-system. The per-frame cursor render samples the swapchain's
 * latest released image. Pass xsc=NULL to hide the cursor.
 */
xrt_result_t
comp_d3d11_service_workspace_set_cursor(struct xrt_system_compositor *xsysc,
                                         struct xrt_swapchain *xsc,
                                         float hot_x, float hot_y,
                                         float size_meters,
                                         bool visible);

/*!
 * spec_version 24: install the controller's reserved-key table on the workspace
 * window. Reserved (vkCode, modifiers) chords are emitted on the public input
 * ring but not forwarded to the focused app. table->count == 0 restores the
 * runtime's built-in default reserved set.
 */
xrt_result_t
comp_d3d11_service_workspace_set_reserved_keys(struct xrt_system_compositor *xsysc,
                                                const struct ipc_workspace_reserved_keys *table);

/*!
 * spec_version 17: set the active controller-pushed overlay source (display-
 * spanning UI such as a taskbar). The caller (IPC handler) resolves the
 * controller-side swapchain id to an xrt_swapchain*; this stashes the borrowed
 * ref + dock params on the service-system. The per-frame overlay render
 * composites the swapchain's latest released image at z = 0 (zero disparity),
 * docked at @p anchor (normalized display position) with @p pivot (normalized
 * sprite UV) and physical size @p size_w_m × @p size_h_m. Pass xsc=NULL to hide.
 *
 * spec_version 21: @p overlay_id keys a small map of overlays; the runtime
 * composites all live ids each frame in ascending-id z-order. This call
 * creates/replaces the slot named by @p overlay_id; !visible or xsc=NULL
 * removes that id (other ids untouched). id 0 is the default slot.
 */
xrt_result_t
comp_d3d11_service_workspace_set_overlay(struct xrt_system_compositor *xsysc,
                                          uint32_t overlay_id,
                                          struct xrt_swapchain *xsc,
                                          float anchor_x, float anchor_y,
                                          float pivot_x, float pivot_y,
                                          float size_w_m, float size_h_m,
                                          bool visible, bool stereo_sbs);

/*!
 * spec_version 26 (ADR-052 Amendment 2): as
 * comp_d3d11_service_workspace_set_overlay, with the overlay on screen
 * @p screen_id. Only that screen's presenter composes it, with @p anchor
 * normalized to that screen and @p size_w_m x @p size_h_m in its metres. 0, or
 * a screen that is not a live secondary presenter (unknown, 2D, removed,
 * single-screen workspace), means the primary -- re-evaluated every frame, so
 * the overlay follows its screen back when it presents again. The tag belongs
 * to the overlay_id slot: an untagged set for the same id moves it back to the
 * primary.
 */
xrt_result_t
comp_d3d11_service_workspace_set_overlay_on_screen(struct xrt_system_compositor *xsysc,
                                                    uint32_t overlay_id,
                                                    struct xrt_swapchain *xsc,
                                                    float anchor_x, float anchor_y,
                                                    float pivot_x, float pivot_y,
                                                    float size_w_m, float size_h_m,
                                                    bool visible, bool stereo_sbs,
                                                    uint64_t screen_id);

/*!
 * Phase 2.C spec_version 8: lazy-create + return the workspace wakeup
 * event handle (Win32 HANDLE on Windows). The IPC handler then DuplicateHandle's
 * it into the controller process so the controller can wait on it instead
 * of polling. Returns NULL on platforms that don't support Win32 events.
 *
 * The runtime owns the source HANDLE and signals it (SetEvent) on every
 * async state change the controller might react to (input event push,
 * focused/hovered slot transition). Auto-reset semantics: SetEvent wakes
 * one waiter and clears immediately.
 */
void *
comp_d3d11_service_workspace_get_wakeup_event(struct xrt_system_compositor *xsysc);

/*!
 * Phase 2.C spec_version 9: set / update per-client visual style applied
 * at workspace content blit time. Style is cached per-slot and applied
 * every render. The style covers corner radius, edge alpha feather, and
 * focus-glow color/intensity/falloff (the focus glow is gated to the
 * currently focused slot at blit time).
 *
 * Returns true on success; false if @p slot is out of range.
 */
struct ipc_workspace_client_style;
bool
comp_d3d11_service_set_client_style_by_slot(struct xrt_system_compositor *xsysc,
                                            int slot,
                                            const struct ipc_workspace_client_style *style);

/*!
 * Phase 2.C spec_version 9: mark slot @p slot as focused (for focus-glow
 * gating at blit time). Mirrors the IPC layer's active_client_index for
 * the compositor's separate `focused_slot` view, so xrSetWorkspaceFocusedClientDXR
 * driven focus changes update the visual state too. @p slot = -1 clears.
 */
void
comp_d3d11_service_set_focused_slot(struct xrt_system_compositor *xsysc, int slot);

/*!
 * Read the compositor's `focused_slot` (-1 = none / workspace not active).
 * This is the workspace focus source of truth — every focus mutation path
 * updates it (both set_focused id forms incl. capture clients, the clear
 * path, click-to-focus, visibility-hide) — so xrGetWorkspaceFocusedClientDXR
 * derives its answer from here rather than from the IPC active_client_index
 * (which capture clients never touch).
 */
int
comp_d3d11_service_get_focused_slot(struct xrt_system_compositor *xsysc);

/*!
 * #1002: has the D3D11 device been lost (TDR / GPU reset / driver update)?
 *
 * Once true the service drives no display processor, refuses new sessions and
 * is counting down to an orderly exit so the connect ladder relaunches it on a
 * fresh device. Exposed so the IPC layer's `[HEALTH]` summary can say so —
 * the observed incident was 162 s of silent failure with nothing in the log
 * naming the cause.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_device_is_removed(struct xrt_system_compositor *xsysc);

/*!
 * #1002: exit the process if the device was lost and the exit delay
 * (`DXR_DEVICE_REMOVED_EXIT_MS`) has passed. A no-op otherwise.
 *
 * The render path already does this on every tick. This entry point is for the
 * IPC server's main loop, which keeps ticking when nothing renders. Call it
 * from that loop only, never from an IPC handler.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_device_removed_exit_if_due(struct xrt_system_compositor *xsysc);

/*!
 * Latest vendor-backend health the panel display processor reported: an
 * XRT_DP_BACKEND_STATE_* value (0 = ok, 1 = degraded, 2 = stale), polled at
 * ~1 Hz by the render thread.
 *
 * A vendor platform service can restart underneath this long-lived process,
 * after which a DP that cannot reconnect keeps returning successful but STALE
 * eye positions — apps weave untracked and the log says nothing. Exposed so
 * the IPC layer's `[HEALTH]` summary can name it. Returns
 * XRT_DP_BACKEND_STATE_OK when unknown (no DP, or a plug-in without the slot).
 *
 * @ingroup comp_d3d11_service
 */
uint32_t
comp_d3d11_service_dp_backend_state(struct xrt_system_compositor *xsysc);

/*!
 * One 10 s `[RENDER]` window as data (Phase 3 / #964 / #918), so the log lines
 * and the status snapshot (ADR-051, phase 2) read the same struct and cannot
 * drift. Filled by the emitter as it drains the window counters; the getter
 * returns the last COMPLETED window.
 *
 * @ingroup comp_d3d11_service
 */
struct comp_d3d11_render_diag
{
	bool valid;               //!< At least one window has completed.
	uint32_t window_s;        //!< Window length, seconds.
	uint32_t capture_renders; //!< Capture-thread renders in the window.
	uint32_t capture_avg_us;  //!< Their average, µs.
	uint32_t client_renders;  //!< Client-driven renders.
	uint32_t client_skips;    //!< Client-driven skips.
	uint32_t client_avg_us;   //!< Client render average, µs.
	uint32_t wait_avg_us;     //!< Render-mutex wait average, µs.

	bool pipe_valid;              //!< The always-on pipeline ran (the `pipe_*` fields are meaningful).
	uint32_t pipe_active_present; //!< Active presenter presents.
	uint32_t pipe_active_skip;    //!< Active presenter probe-then-skips.
	uint32_t pipe_active_backoff; //!< Watchdog / occlusion parking.
	uint32_t pipe_flat_present;   //!< Flat presenter presents.
	uint32_t pipe_flat_skip;      //!< Flat presenter skips.
	uint32_t slot_token_stored;   //!< App-chain slots the pacer won.
	uint32_t slot_token_spent;    //!< Presents on such a slot.
	uint32_t slot_token_refused;  //!< Slots won on a chain that was released meanwhile.
	uint32_t slot_held_spent;     //!< Presents on a slot kept from an earlier frame.
	uint32_t slot_none;           //!< Presents on a waitable app chain without a slot.
	uint32_t pipe_rebind;         //!< Presenter rebinds.
	uint32_t dp_stale_recreate;   //!< DP recreations after a STALE backend.
	uint32_t atlas_contention;    //!< Atlas reads skipped mid-write (#1018).
	uint32_t ctx_waits;           //!< Immediate-context waits (#1589).
	int presenter;                //!< `enum d3d11_presenter_kind` at emit.
	uint32_t recipe_hold;         //!< Recipe holds.
	uint32_t zones_skip;          //!< Zones-composite skips.
	uint32_t ui_acq_skip;         //!< UI acquire skips.

	bool split_available;      //!< Stage A of the weave-on-scanout split succeeded (#918).
	int split_active;          //!< The split is engaged.
	uint64_t xb_kb;            //!< Bridge atlas transport, KiB per window.
	int xb_degraded;           //!< The cross-adapter fence watchdog gave up.
	uint32_t pipe_dev_rebind;  //!< Output-device rebinds.
	uint32_t flat_skip;        //!< Flat skips on the split.
	uint32_t maskpub_skip;     //!< Mask-publish skips.
	uint32_t no_slot;          //!< Frames with no bridge slot.
	uint32_t out_crop;         //!< Frames rescued by the output-device crop.
	char ingress[12];          //!< "adaptive" / "direct" / "staged" / "none".
	uint64_t ing_direct;       //!< Direct ingress submits (window).
	uint64_t ing_staged;       //!< Staged ingress submits (window).
	uint64_t ing_rebind;       //!< Settled source changes (lifetime).
	uint64_t ing_churn;        //!< Unsettled key changes (lifetime).
	uint64_t ing_leak;         //!< Dropped opens (lifetime; any non-zero is a bug).
	char split_off_reason[80]; //!< Why the split is off (iff !split_available).
};

/*!
 * ADR-051: copy the last completed `[RENDER]` window into @p out (zeroed, with
 * `valid = false`, before the first one completes). Safe from any thread.
 *
 * @ingroup comp_d3d11_service
 */
void
comp_d3d11_service_get_render_diag(struct xrt_system_compositor *xsysc, struct comp_d3d11_render_diag *out);

/*!
 * One client compositor's live facts for the display status snapshot
 * (ADR-051 D3, phase 2) — what the `[HEALTH]` / `[RENDER]` structs do not
 * carry per client.
 *
 * @ingroup comp_d3d11_service
 */
struct comp_d3d11_client_status
{
	//! The compositor is a live client of this service (false: everything below is zero).
	bool live;
	//! Who presents it, as an `enum xrt_status_presenter` value.
	uint32_t presenter;
	//! The DP that answers this client's eye query answered.
	bool eyes_answered;
	//! ...and reports a tracked viewer.
	bool is_tracking;
	//! The client's window (its canvas), as `system_get_client_window_metrics` reports it.
	struct xrt_window_metrics window;
	//! Screen whose DP holds the window handle (multi-screen owner), 0 = no segment manager.
	uint64_t owner_screen;
	//! The segment table the last direct weave took + per-segment eyes (count 0 = one view set).
	struct xrt_segment_metrics segments;
	//! ADR-062 D1: the default policy tracks this client's window (it presents for the lease holder).
	bool vis_tracked;
	//! ...and it is hidden on the 3D screen (debounced: the lens wish is 2D).
	bool vis_hidden;
	//! ...hidden on every screen (tier 2: weave and present skipped).
	bool vis_hidden_everywhere;
	//! ...why, as an `enum u_wv_reason` value.
	uint32_t vis_reason;
	//! ...the process owning the largest occluder when covered ("" = none).
	char vis_occluder[64];
};

/*!
 * ADR-051: fill @p out for client compositor @p xc. Read-only and safe against
 * the client's concurrent teardown: @p xc is dereferenced only after it is
 * found in the service's live-client registry, which is held (under the
 * render mutex) for the whole read, so a compositor being destroyed is either
 * still whole or already skipped. Any IPC thread.
 *
 * @return false when @p xc is not (or no longer) a live client of this service.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_get_client_status(struct xrt_system_compositor *xsysc,
                                     struct xrt_compositor *xc,
                                     struct comp_d3d11_client_status *out);

/*!
 * #964 (D-5): is the COMPOSITOR the one focus authority right now?
 *
 * True on the always-on pipeline (i.e. always, unless DXR_LEGACY_STANDALONE=1):
 * the slot table owns focus whether or not a workspace controller is attached,
 * because the "newest presenting client wins" default rule moved into
 * `pipeline_default_policy_render`. The IPC layer must then STOP writing
 * `active_client_index` from its own rule (predict_frame promotion, the
 * session-active fallback) and only mirror — two writers produce the observed
 * focused=1/focused=0 event flap when a second client joins.
 *
 * False under `DXR_LEGACY_STANDALONE=1`, where each client owns its own
 * presenter and the inherited IPC-side rule is still correct.
 *
 * @ingroup comp_d3d11_service
 */
bool
comp_d3d11_service_focus_is_authoritative(struct xrt_system_compositor *xsysc);

/*!
 * #962: the focused slot's client compositor as an `xrt_compositor *` for
 * POINTER-IDENTITY matching against `ipc_client_state.xc` — never dereference
 * it. NULL when nothing is focused, the focused slot is a capture (non-IPC)
 * client, or workspace mode is off. Takes render_mutex; call it OUTSIDE
 * global_state.lock. This is how the IPC layer derives its active client from
 * the one focus authority.
 */
struct xrt_compositor *
comp_d3d11_service_get_focused_xc(struct xrt_system_compositor *xsysc);

/*!
 * spec_version 10: mark slot @p slot as having a Win32 modal popup open
 * (@p is_open = true) or closed (false). Called from
 * ipc_handle_session_set_modal_state when an app-side CBT hook
 * (`oxr_workspace_modal_win32`) detects a dialog being created or
 * destroyed. Drives MODAL_OPEN / MODAL_CLOSE event emission to the
 * workspace controller (so the shell can dim + drop swap-chain topmost +
 * 3D→2D toggle), and feeds the per-client frame-starvation timeout
 * extension so the compositor keeps presenting the last-good frame while
 * the user interacts with the dialog. @p slot out of range is a no-op.
 */
void
comp_d3d11_service_set_client_modal_state(struct xrt_system_compositor *xsysc, int slot, bool is_open);

/*!
 * XR_DXR_workspace_file_dialog (Tier 1): app-side
 * `xrRequestFilePickerDXR` arrived as `session_request_file_picker`.
 * The compositor allocates a monotonic request_id, stores a record
 * keyed by (request_id → slot, info), and emits an
 * IPC_WORKSPACE_INPUT_EVENT_FILE_PICKER_REQUEST event for the controller
 * to drain. Returns XRT_SUCCESS and writes the allocated id to
 * @p out_request_id; the controller fetches the full info via
 * comp_d3d11_service_workspace_get_file_picker_request.
 *
 * Returns XRT_ERROR_IPC_FAILURE if no slot is bound (the call should
 * not have reached the runtime in that case) or if the pending-request
 * table is full.
 */
xrt_result_t
comp_d3d11_service_workspace_post_file_picker_request(struct xrt_system_compositor *xsysc,
                                                       int slot,
                                                       const struct ipc_file_picker_info *info,
                                                       uint64_t *out_request_id);

/*!
 * Controller-side fetch: resolve a request_id back to (client_id,
 * info). Returns XRT_SUCCESS regardless of hit/miss; @p *out_found is
 * set to 1 on hit, 0 on miss. The IPC layer returns the same struct on
 * miss with a zeroed info, so the controller doesn't have to special-
 * case error paths.
 */
xrt_result_t
comp_d3d11_service_workspace_get_file_picker_request(struct xrt_system_compositor *xsysc,
                                                      uint64_t request_id,
                                                      uint32_t *out_found,
                                                      uint32_t *out_client_id,
                                                      struct ipc_file_picker_info *out_info);

/*!
 * Controller-side: deliver a file-picker result. The runtime looks up
 * the requesting slot, pushes XRT_SESSION_EVENT_FILE_PICKER_COMPLETE on
 * its session-event sink, and drops the pending entry. Late results
 * for a slot that no longer exists (requester crashed / session
 * destroyed) are logged once and discarded.
 *
 * `result_code` is an `XrFilePickerResultDXR` value; `path` is
 * NUL-terminated UTF-8 (empty for non-SUCCESS outcomes).
 */
xrt_result_t
comp_d3d11_service_workspace_file_picker_result(struct xrt_system_compositor *xsysc,
                                                 uint64_t request_id,
                                                 uint32_t result_code,
                                                 const struct ipc_file_picker_result_path *path);

/*!
 * Workspace controller request to flip display rendering mode (#234).
 * Routes through the acked-flip + curtain path on the multi-compositor so
 * the broadcast / per-slot ack / DP flip are properly sequenced with curtain
 * masking. Returns true if the request was accepted; false if the system
 * doesn't have a multi-compositor (caller should fall back to the legacy
 * immediate path). Called from oxr_xrRequestDisplayRenderingModeDXR when
 * the calling session is a workspace controller — keeps the controller's
 * legitimate mode authority but ensures the catch-up window is masked.
 */
bool
comp_d3d11_service_workspace_request_mode_flip(struct xrt_system_compositor *xsysc,
                                               uint32_t mode_index);

/*!
 * XR_DXR_view_rig (#396 W7): store / clear the workspace controller's imposed
 * view rig. In workspace mode the workspace owns view geometry — a client's own
 * chained rig is gated inert, and this override (applied in
 * ipc_try_get_sr_view_poses) governs the app clients' locates. Pass a rig with
 * type == XRT_VIEW_RIG_NONE, or @p rig == NULL, to clear. Returns true on success.
 */
bool
comp_d3d11_service_set_workspace_view_rig(struct xrt_system_compositor *xsysc, const struct xrt_view_rig *rig);

/*!
 * XR_DXR_view_rig (#396 W7): read the current workspace view-rig override into
 * @p out_rig (type == XRT_VIEW_RIG_NONE when none). Returns true on success.
 */
bool
comp_d3d11_service_get_workspace_view_rig(struct xrt_system_compositor *xsysc, struct xrt_view_rig *out_rig);

/*!
 * Force-reset the display to 3D on workspace activate (#234).
 *
 * Bypasses the acked-flip state machine's no-op guard so the DP gets
 * `request_display_mode(true)` even if `active_rendering_mode_index` already
 * says mode 1. The runtime's view of the index can disagree with the actual
 * hardware state across service restarts (struct zero-init leaves
 * sys->hardware_display_3d=false while device defaults to mode 1) or after
 * external vendor-SDK toggles. This guarantees a clean 3D start.
 *
 * Returns true if the force-reset ran, false if no multi_comp or no DP.
 */
bool
comp_d3d11_service_force_display_3d(struct xrt_system_compositor *xsysc);

/*!
 * Phase 2.C spec_version 9: set per-capture-client style. @p slot_index is
 * the same convention as comp_d3d11_service_set_capture_client_window_pose
 * (client_id - 1000 from the IPC layer).
 */
bool
comp_d3d11_service_set_capture_client_style(struct xrt_system_compositor *xsysc,
                                            int slot_index,
                                            const struct ipc_workspace_client_style *style);

/*! @} */

/*!
 * @name Phase 2 workspace_sync_fence
 * @{
 */

/*!
 * Phase 2: export the per-IPC-client `workspace_sync_fence` shared NT handle
 * for the IPC layer to `DuplicateHandle` into the client process. The handle
 * is created at session start (`system_create_native_compositor`) on the
 * service device; the IPC client opens it via `ID3D11Device5::OpenSharedFence`
 * and signals a monotonic value once per `xrEndFrame`. The service queues a
 * GPU-side `ID3D11DeviceContext4::Wait` on the per-view loop instead of the
 * legacy CPU-side `IDXGIKeyedMutex::AcquireSync`.
 *
 * Returns `false` when @p xc is not a D3D11 service compositor (other native
 * compositor types do not expose this fence) or when the fence path is
 * disabled for this client (e.g. bridge-relay / workspace-controller sessions
 * with no render resources). In that case the legacy KeyedMutex path stays
 * in effect and the IPC handler emits zero handles to the client.
 */
bool
comp_d3d11_service_compositor_export_read_done_fence(struct xrt_compositor *xc,
                                                     xrt_graphics_sync_handle_t *out_handle);

bool
comp_d3d11_service_compositor_export_workspace_sync_fence(struct xrt_compositor *xc,
                                                          xrt_graphics_sync_handle_t *out_handle);

/*!
 * Phase 2: stash the latest per-frame fence value the IPC client just
 * signaled. Called by the `compositor_layer_sync` IPC handler before it
 * dispatches the layer commit; the per-view loop in `compositor_layer_commit`
 * reads this atomic to decide whether the tile is fresh (queue GPU `Wait`)
 * or stale (skip-blit, reuse the persistent atlas slot's prior content).
 *
 * No-op when @p xc is not a D3D11 service compositor — keeps the IPC handler
 * indifferent to the underlying compositor backend.
 */
void
comp_d3d11_service_compositor_set_workspace_sync_fence_value(struct xrt_compositor *xc, uint64_t value);

/*!
 * #551 — export the per-client SHARED transparent-output texture handle (+ its
 * pixel dims) for the IPC client to import and present transparently via its
 * own DirectComposition swap chain. Returns false when @p xc is not a D3D11
 * service compositor or the client did not request a transparent background.
 */
bool
comp_d3d11_service_compositor_export_transparent_output(struct xrt_compositor *xc,
                                                        xrt_graphics_buffer_handle_t *out_handle,
                                                        uint32_t *out_width,
                                                        uint32_t *out_height,
                                                        uint64_t *out_hwnd);

/*!
 * #3134 — a client-presents session's window may have changed size (a user
 * resize, maximise, or a DPI change on a move to another screen). Measures the
 * window and, when the output has another size, replaces it. The fence stays and
 * keeps counting.
 *
 * Call on the client's own IPC thread between two commits (its RPCs are
 * serialised, and the weave runs inside the commit).
 *
 * @param have_width,have_height The size of the output the client holds, 0x0 when
 *                               it holds none that is still woven into.
 * @param out_first_fence_value  The first fence value woven into the returned
 *                               output; earlier values are in the previous one.
 * @return true with a handle (still owned by the service) when the client must
 *         import an output; false when the one it holds is right, the window
 *         has no client area, or no new output could be made.
 */
bool
comp_d3d11_service_compositor_follow_transparent_output(struct xrt_compositor *xc,
                                                        uint32_t have_width,
                                                        uint32_t have_height,
                                                        xrt_graphics_buffer_handle_t *out_handle,
                                                        uint32_t *out_width,
                                                        uint32_t *out_height,
                                                        uint64_t *out_first_fence_value);

/*!
 * #551 — export the service→client transparent-output fence handle (the service
 * signals it after each weave; the client GPU-waits before presenting).
 */
bool
comp_d3d11_service_compositor_export_transparent_output_fence(struct xrt_compositor *xc,
                                                              xrt_graphics_sync_handle_t *out_handle);

/*
 * XR_DXR_weave v27 (ADR-067): several weave windows per client.
 *
 * Implemented by comp_d3d11_service_weave_window.cpp, which refuses until the
 * per-window engine (work package R3) fills it in.
 *
 * Calling rules, the same for every engine:
 *
 *  - All of them run on the client's own IPC thread. A session uses window
 *    objects or its implicit window, never both (the state tracker enforces it;
 *    the wire is not trusted, so an engine still has to stay sane if a client
 *    mixes them).
 *  - _select makes @p window_id the client's CURRENT window. From then on every
 *    existing comp_d3d11_service_weave_* entry point of this client that is
 *    per window (geometry, submit and its per-submit setters, flat regions, lift
 *    rects, cursor, present feedback, output / fence / segment getters, snap)
 *    acts on that window. A client that never selects acts on its implicit
 *    window, as before v27. false = no such window.
 *  - A submit for a window that cannot be woven now returns false from the
 *    existing submit entry point, exactly like a transient refusal; _get_state
 *    tells the two apart.
 */

/*!
 * Create the client's window for @p hwnd (0 where the platform has no handle)
 * with the caller's @p geometry (never NULL; valid 0 = none given).
 *
 * @return XRT_SUCCESS with a non-zero @p out_window_id that is never reused in
 *         the client's life; XRT_ERROR_FEATURE_NOT_SUPPORTED when this engine
 *         weaves one window per client (the app falls back to it);
 *         XRT_ERROR_WEAVE_WINDOW_LIMIT at XRT_WEAVE_MAX_WINDOWS live windows or
 *         earlier; XRT_ERROR_WEAVE_REFUSED for anything else.
 */
xrt_result_t
comp_d3d11_service_weave_window_create(struct xrt_compositor *xc,
                                       uint64_t hwnd,
                                       const struct xrt_weave_window_geometry *geometry,
                                       uint32_t *out_window_id);

/*!
 * Destroy a window. Its areas are out of the published mask when this returns.
 * Destroying the client's compositor destroys what is left without a call.
 */
xrt_result_t
comp_d3d11_service_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id);

//! Make @p window_id the client's current window.
bool
comp_d3d11_service_weave_window_select(struct xrt_compositor *xc, uint32_t window_id);

/*!
 * The window's submit of no 3D area: withdraw its areas from the mask. _get_state
 * then reports XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY (or FLAT_GONE).
 */
bool
comp_d3d11_service_weave_window_submit_empty(struct xrt_compositor *xc, uint32_t window_id);

/*!
 * The outcome of the window's LAST submit: WOVEN when it wove; FLAT_* when the
 * window itself could not be woven, so the caller is told to draw it flat;
 * XRT_WEAVE_WINDOW_STATE_NONE when the submit was refused for a reason that is not
 * the window's (the caller retries, as before v27).
 */
bool
comp_d3d11_service_weave_window_get_state(struct xrt_compositor *xc,
                                          uint32_t window_id,
                                          struct xrt_weave_window_state *out_state);

struct u_weave_window_published; // util/u_weave_peer.h

/*!
 * @name Per-window reads (ADR-067 section 6.4)
 *
 * They name the window, and none of them reads or changes the client's CURRENT
 * window: a locate for one window may come between another window's select and its
 * calls. A window this client does not have answers false (0 ids) - never another
 * window's data, and never the session's.
 * @{
 */

/*!
 * The client's live windows, oldest first (ids only grow, so ascending).
 *
 * Also called for OTHER clients, from any IPC thread and from the server's main
 * loop, with global_state.lock held: leaf locks only.
 *
 * @return how many ids were written, at most @p capacity.
 */
uint32_t
comp_d3d11_service_weave_window_enumerate(struct xrt_compositor *xc, uint32_t *out_ids, uint32_t capacity);

/*!
 * What the engine last published for the window (u_weave_peer.h). Same callers and
 * the same locking rule as _enumerate. key.window_id is the @p hwnd of the create.
 * true = the window exists, whether or not it ever wove.
 */
bool
comp_d3d11_service_weave_window_get_published(struct xrt_compositor *xc,
                                              uint32_t window_id,
                                              struct u_weave_window_published *out);

/*!
 * The window's client area as it is now, relative to the SESSION screen (the one
 * xrt_system_compositor_info describes), whichever screen the window is on: size
 * in px and metres, and the offset of its centre from that screen's centre. The
 * client's own IPC thread only. false = no such window, or not placed yet.
 */
bool
comp_d3d11_service_weave_window_get_metrics(struct xrt_compositor *xc,
                                            uint32_t window_id,
                                            struct xrt_window_metrics *out);

/*!
 * The viewer's eyes for the window's views at @p at_timestamp_ns, in the SESSION
 * screen's display space, from a display processor of this client that is on that
 * screen: the window's own, else any other this client has there. false = there is
 * none; the views are then framed for the nominal viewer. The eyes for another
 * screen travel in the published segments, never here. The client's own IPC
 * thread only.
 */
bool
comp_d3d11_service_weave_window_get_eyes(struct xrt_compositor *xc,
                                         uint32_t window_id,
                                         int64_t at_timestamp_ns,
                                         struct xrt_eye_positions *out);
/*! @} */

/*!
 * XR_DXR_weave (#625) — window-bound synchronous weave service. An ADDITIVE
 * path, distinct from the steady swapchain frame loop: the caller (a
 * present-owner) hands a pre-weave SBS texture + a window-relative rect, the DP
 * weaves the sub-rect into a server-allocated output texture, and the caller
 * presents the result itself. The DP does ALL weaving (ADR-007 / ADR-019); this
 * is wire plumbing + the texture/fence handback (generalizes the #551
 * transparent-output handback to a caller input texture + an output sub-rect).
 *
 * All four return false when @p xc is not a D3D11 service compositor.
 *
 * @c weave_bind_window stores the present-owner's HWND for DP phase-snap.
 */
bool
comp_d3d11_service_weave_bind_window(struct xrt_compositor *xc, uint64_t hwnd);

/*!
 * Import the caller's pre-weave SBS texture, run the DP weave into the
 * (server-allocated, bound-window-sized) output texture confined to @p rect_*
 * via canvas_offset/size, signal the output fence, and return the output dims +
 * the fence value the caller waits on. Synchronous. Also returns the DP's
 * current tracked eye positions in @p out_eyes — the interlace is DP-internal
 * (reads the vendor tracker), so eyes flow OUT for the caller's off-axis
 * (look-around) rendering, not in.
 *
 * Two input-layout contracts, discriminated by @p rect_count (spec v3 batch):
 * - @p rect_count == 0 (legacy): the input is an element-sized 2x1 SBS atlas
 *   for @p rect_x/y/w/h; @p rects is ignored. Byte-equivalent to spec v2.
 * - @p rect_count >= 1 (batch): the input is bound-window-client-sized with
 *   each rect's SBS content at that rect's own window position; every rect is
 *   woven into the shared output and the fence is signaled ONCE after the
 *   last rect. @p rect_x/y/w/h are ignored.
 *
 * v4 overlay atlas (browser#18): when @p overlay_handle is valid it is a
 * window-sized premultiplied-alpha RGBA atlas composited OVER the woven output
 * (final = woven*(1 - a) + overlay) before the fence is signaled — reusing the
 * DP's Local2D/masked-composite leg. @p overlay_rect_count 0 = whole atlas.
 * Pass XRT_GRAPHICS_BUFFER_HANDLE_INVALID for no overlay.
 *
 * v5 firstChunk (browser#22): when @p weave_frame_first is true the woven
 * output AND the batch path's SBS scratch are cleared to premultiplied
 * transparent (0,0,0,0) BEFORE process_atlas, so regions between the woven tiles
 * are transparent (not stale from a prior frame). A present-owner sets it on the
 * first submit of a frame so it can draw the woven output back WHOLE-WINDOW
 * (opaque tiles replace the page, transparent gaps show it); a frame split
 * across multiple submits sets it on the first submit alone.
 *
 * #1058: false no longer means "never clear the output". The output is a
 * persistent texture every path only ever writes into, and the legacy
 * @p rect_count == 0 path weaves with canvas = the element rect, so anything
 * outside it stays as some earlier frame left it — trails that survive
 * navigation. When a caller never sets @p weave_frame_first, the implementation
 * infers the frame boundary on that path from the set of input handles seen
 * since the last clear (one input texture per element, an element submits once
 * per frame, so the first repeat starts a new frame) and clears the output
 * there. What false still preserves is the SBS SCRATCH accumulation across
 * submits of one frame.
 *
 * v6 N-view atlas (#774): a non-NULL @p layout with view_count > 0 REPLACES the
 * batch path's per-rect squeezed-SBS contract with the layout every other
 * DisplayXR app uses. @p in_handle is then a worst-case-sized multiview atlas
 * (ADR-010) with tiles packed contiguously from the top-left at
 * layout->content_view_w/h, so the runtime skips the per-rect unpack blits
 * entirely and either hands the atlas to the DP as-is (zero-copy, when it
 * exactly fills the active mode's atlas per ADR-030) or crops the packed region
 * first. @p rects then carry only a scope hint (zone mask / caller draw-back),
 * so XR_WEAVE_SUBMIT_MAX_RECTS_DXR stops bounding elements per frame. NULL (or
 * view_count 0) keeps the v3/v4/v5 behavior byte-for-byte.
 *
 * v8 per-region hardware wish (browser#88): @p flat_rects name the regions of
 * this submit that must be PHYSICALLY FLAT. The weave path publishes
 * union(@p rects) minus union(@p flat_rects) — plus whatever
 * @ref comp_d3d11_service_weave_set_screen_flat_regions has latched — to the
 * panel DP's zone-wish channel, so the physical 3D element follows the content
 * instead of holding the whole panel behind the lens. ADVISORY and HARDWARE-ONLY:
 * nothing here changes a woven pixel (ADR-027 D6 / ADR-030), and
 * @p flat_rect_count 0 with no latch is byte-for-byte the pre-v8 behaviour.
 *
 * Handle ownership (#2605): NT @p in_handle and @p overlay_handle are owned by
 * this call on EVERY return, true or false — each is either adopted by the
 * per-client import cache or closed. Legacy DXGI handles are never closed.
 */
bool
comp_d3d11_service_weave_submit(struct xrt_compositor *xc,
                               xrt_graphics_buffer_handle_t in_handle,
                               bool in_is_dxgi,
                               int32_t rect_x,
                               int32_t rect_y,
                               uint32_t rect_w,
                               uint32_t rect_h,
                               uint32_t rect_count,
                               const struct xrt_rect *rects,
                               xrt_graphics_buffer_handle_t overlay_handle,
                               bool overlay_is_dxgi,
                               uint32_t overlay_rect_count,
                               const struct xrt_rect *overlay_rects,
                               bool weave_frame_first,
                               const struct xrt_weave_atlas_layout *layout,
                               uint32_t flat_rect_count,
                               const struct xrt_rect *flat_rects,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint64_t *out_fence_value,
                               struct xrt_eye_positions *out_eyes);

/*!
 * XR_DXR_weave v8 (browser#88): latch this present-owner's STICKY screen-space
 * flat regions (xrWeaveSetScreenFlatRegionsDXR).
 *
 * @p screen_rects are ABSOLUTE PHYSICAL SCREEN pixels (y-down), unlike the
 * window-relative per-submit list — screen-anchored furniture (a browser's
 * toolbar / tab strip) stays flat wherever the window moves under it. The latch
 * REPLACES any previous one; @p rect_count 0 clears it. Both lists compose: every
 * submit subtracts the latch AND its own flat rects from the published wish.
 *
 * Applied IMMEDIATELY — when a wish is currently published this re-rasters and
 * republishes it before returning (taken under render_mutex from the IPC thread,
 * the same bounded pattern the #815 mode-request drain uses), so the panel does
 * not wait for the next submit. Advisory and hardware-only, exactly as the
 * per-submit list.
 *
 * @return true when the latch was stored (whether or not a republish was needed).
 */
bool
comp_d3d11_service_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                                 uint32_t rect_count,
                                                 const struct xrt_rect *screen_rects);

/*!
 * XR_DXR_weave v14 (XrWeaveSubmitOverlayUnchangedDXR): what the NEXT
 * @ref comp_d3d11_service_weave_submit declares about its overlay atlas — true =
 * same pixels as the previous accepted submit's, so the display processor may
 * reuse its lens prefilter of the 2D layer (ADR-027 Amendment). Per submit: the
 * submit consumes and clears it. Same per-submit setter pattern as the desktop-
 * Linux engine's v13 comp_multi_weave_linux_set_mono_in_2d.
 */
void
comp_d3d11_service_weave_set_overlay_unchanged(struct xrt_compositor *xc, bool overlay_unchanged);

/*!
 * #2289: tag the client's per-client capture trigger with its executable
 * basename (`%TEMP%\displayxr_atlas_trigger.<tag>`), the Windows twin of the
 * POSIX weave engines' #2207 tag. Set per submit from the IPC handler; "" or
 * NULL = the global trigger only.
 */
void
comp_d3d11_service_weave_set_capture_tag(struct xrt_compositor *xc, const char *tag);

/*!
 * XR_DXR_weave v15 (XrWeaveSubmitOverlayFilterDXR): the lens-filter strength
 * the NEXT @ref comp_d3d11_service_weave_submit asks for its overlay, [0,1];
 * negative = the display processor's own default. Per submit: consumed and
 * reset by the submit, same pattern as the v14 setter above.
 */
void
comp_d3d11_service_weave_set_overlay_filter_strength(struct xrt_compositor *xc, float strength);

/*!
 * XR_DXR_weave v24 (XrWeaveSubmitInputFenceDXR): the NEXT
 * @ref comp_d3d11_service_weave_submit's input has no keyed mutex and is ready
 * once the session's input fence (@ref comp_d3d11_service_weave_export_input_fence)
 * reaches @p value; 0 = the keyed-mutex contract. Per submit, consumed and reset
 * by the submit like the v14 / v15 setters.
 */
void
comp_d3d11_service_weave_set_input_fence_value(struct xrt_compositor *xc, uint64_t value);

/*!
 * XR_DXR_cursor_depth v6 (ADR-046 Amendment 1): which lift rects of the last
 * @ref comp_d3d11_service_weave_submit got the depth cursor — bit i = the
 * submit's i-th lift binding (XrWeaveSubmitLiftRectsDXR::lifts[i]).
 */
uint32_t
comp_d3d11_service_weave_lift_cursor_mask(struct xrt_compositor *xc);

/*!
 * XR_DXR_weave v21 (XrWeaveSubmitPresentFeedbackDXR): when earlier woven frames
 * of this present-owner session reached the screen. The service pairs each
 * report with the weave start it recorded for that fenceValue and from then on
 * hands the display processor the forward horizon of every weave
 * (set_predicted_scanout). Present times are nanoseconds on the runtime's
 * monotonic clock (QueryPerformanceCounter scaled to ns), which is what DXGI's
 * frame statistics report. No report, or none for a second: horizon unknown.
 * Ignored with DXR_WEAVE_PRESENT_FEEDBACK=0.
 */
void
comp_d3d11_service_weave_present_feedback(struct xrt_compositor *xc, const struct xrt_weave_present_feedback *feedback);

/*!
 * XR_DXR_cursor_depth v8 (ADR-046 Amendment 4): stage the weave-rect cursor
 * request for the NEXT @ref comp_d3d11_service_weave_submit of @p xc. Per
 * submit, like the lift rects: the submit consumes it; a submit without one
 * does no cursor work.
 */
void
comp_d3d11_service_weave_set_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req);

/*!
 * XR_DXR_cursor_depth v8: the texture carrier of sprite generation
 * @p info->generation. Takes ownership of @p handle (an NT handle is closed
 * once imported or replaced; a DXGI global handle is never closed).
 */
void
comp_d3d11_service_weave_set_cursor_sprite_texture(struct xrt_compositor *xc,
                                                   xrt_graphics_buffer_handle_t handle,
                                                   bool is_dxgi,
                                                   const struct xrt_weave_cursor_sprite_texture *info);

//! XR_DXR_cursor_depth v8: what the last submit's cursor request drew (zero if none).
void
comp_d3d11_service_weave_get_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state);

/*!
 * Export the persistent server-allocated weaved-output texture handle (+ dims)
 * for the caller to import once and present each frame. Returns false until the
 * first successful @ref comp_d3d11_service_weave_submit has allocated it.
 */
bool
comp_d3d11_service_weave_export_output(struct xrt_compositor *xc,
                                       xrt_graphics_buffer_handle_t *out_handle,
                                       uint32_t *out_width,
                                       uint32_t *out_height);

/*!
 * Export the service→caller weave fence handle (the service signals it after
 * each weave; the caller GPU-waits before presenting).
 */
bool
comp_d3d11_service_weave_export_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t *out_handle);

/*!
 * XR_DXR_weave v24: the caller-to-service input fence (the caller signals it after
 * writing a submit's input, the service only reads it). Created on the first
 * call and kept for the session; the handle stays owned by the compositor.
 */
bool
comp_d3d11_service_weave_export_input_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t *out_handle);

/*!
 * XR_DXR_display_info xrRequestEyeTrackingModeDXR from an IPC session client
 * (0 = MANAGED, 1 = MANUAL; anything else is ignored). Latched as the client's
 * wish; the render thread applies it to the panel display processor while the
 * client holds the panel on the direct path (no workspace controller, or a
 * controller's foreground override to the client's own window) and the panel
 * DP weaves it. When the client loses the panel or leaves, the DP is handed
 * the next holder's wish or the system default mode. Under a controller's
 * compose the workspace owns mode and the panel carries the default.
 */
void
comp_d3d11_service_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode);

/*!
 * Snap a proposed window rect to the nearest interlace-phase-aligned screen
 * position (window-drag phase lock, #625). Forwards the drag-start origin
 * top-left + the proposed target top-left (absolute screen pixels) to the DP's
 * @ref xrt_display_processor_d3d11::snap_window_rect and returns the snapped
 * top-left. The snap math + lens params stay vendor-internal (ADR-019). Returns
 * false when @p xc is not a D3D11 service compositor or the DP has no snap
 * support — the caller then uses @p target_x/@p target_y unchanged.
 */
bool
comp_d3d11_service_weave_snap_window_rect(struct xrt_compositor *xc,
                                          int32_t origin_x,
                                          int32_t origin_y,
                                          int32_t target_x,
                                          int32_t target_y,
                                          int32_t *out_x,
                                          int32_t *out_y);

/*!
 * Window-drag phase snap for an ordinary IPC session client whose own window
 * the service presents into (PRESENTER_APP_HWND on the direct single-client
 * path). Same in/out contract as
 * @ref comp_d3d11_service_weave_snap_window_rect (absolute desktop px,
 * drag-start and proposed top-left in, snapped top-left out; here the points
 * are the bound window's CLIENT-AREA origin, not its frame), but it answers
 * only while the panel display processor weaves THIS client's window into
 * that window (comp_app_snap_policy.h): under a workspace controller's
 * compose, for an unfocused client, on the legacy standalone path, with no or
 * a removed device, or with a DP that has no snap support it returns false
 * and the caller keeps the proposed position. Takes render_mutex.
 */
bool
comp_d3d11_service_app_snap_window_rect(struct xrt_compositor *xc,
                                        int32_t origin_x,
                                        int32_t origin_y,
                                        int32_t target_x,
                                        int32_t target_y,
                                        int32_t *out_x,
                                        int32_t *out_y);

/*!
 * XR_DXR_weave v19 (#1884, ADR-047 Amendment 4): what the last accepted
 * @ref comp_d3d11_service_weave_submit of this present-owner did per screen —
 * the bound window's segment table (count 0 = woven by one display processor)
 * with every segment's eyes, the primary's being the submit's own base eyes.
 * The client cuts its submitted rects at the table's seams (u_weave_rect_parts).
 *
 * Only a client that sent `compositor_segments_enable` is ever segmented, and
 * only batch / v6 submits; otherwise the table is empty.
 *
 * @return true when the last submit was woven per segment.
 */
bool
comp_d3d11_service_weave_get_segments(struct xrt_compositor *xc, struct xrt_segment_metrics *out);

/*!
 * ADR-047 Amendment 10 over IPC: the rendering-mode table client @p xc's app
 * is told, as its last weave / locate computed it from where its window is
 * (the direct pipeline's app window, the present-owner's bound window, the
 * workspace tile's footprint), and the window it was framed against
 * (@p out_key, the HWND as id). Called by the IPC main loop with
 * global_state.lock held: takes only the client's leaf `seg_mutex`.
 *
 * @return true once a table was computed for it (authoritative for that
 *         window, valid or not; the last one stands while the client is not
 *         woven); false = never (a peer weaving the same window may answer,
 *         else the head's table stands).
 */
struct u_weave_window_key;
struct xrt_effective_mode_table;
bool
comp_d3d11_service_get_published_table(struct xrt_system_compositor *xsysc,
                                       struct xrt_compositor *xc,
                                       struct u_weave_window_key *out_key,
                                       struct xrt_effective_mode_table *out_table);

/*!
 * XR_DXR_weave v19 cheap split signal (ADR-047 Amendment 4, addendum): the
 * segment count of the table this present-owner's last accepted submit
 * published — what `weave_submit`'s reply carries so the client fetches the
 * table (`weave_get_segments`) only when it is non-zero. 0 = one display
 * processor (every window on one screen, every client that never enabled
 * segments).
 */
uint32_t
comp_d3d11_service_weave_segment_count(struct xrt_compositor *xc);

/*!
 * XR_DXR_weave v23 (XrWeaveOutputDisplayTimeDXR): the display time predicted
 * for the present-owner weave this session's last weave_submit ran, and for its
 * next submit — the horizon published to the display processor from the
 * caller's present feedback (grid by default; DXR_WEAVE_PF_QUEUE /
 * DXR_WEAVE_PF_GRID choose, DXR_WEAVE_PRESENT_FEEDBACK=0 switches it off).
 * Monotonic ns. False (and @p out zeroed) when that weave published nothing.
 */
bool
comp_d3d11_service_weave_get_display_time(struct xrt_compositor *xc, struct xrt_weave_display_time *out);

/*!
 * XR_DXR_weave v12 §5e on Windows (ADR-060 R3): the window origin the last
 * ACCEPTED submit of @p xc was phased for, desktop-absolute device px, with its
 * serial (monotonic, >= 1). Known only when the client's weave DP is windowless
 * (the service fed that origin to `set_present_origin`); a window-bound vendor
 * weaver reads its window itself, so nothing exact can be reported — false,
 * all outputs 0, the pre-R3 reply.
 */
bool
comp_d3d11_service_weave_get_woven_origin(struct xrt_compositor *xc,
                                          int32_t *out_x,
                                          int32_t *out_y,
                                          uint64_t *out_serial);

/*!
 * The screen a zone-scoped locate of client @p xc must be framed against
 * (ADR-047 Amendment 4, addendum): when the window @p xc frames its locates
 * against is woven per screen and the element @p zone (window px) lies wholly
 * on a NON-primary screen of it (u_weave_zone_screen_segment, with the live
 * client size @p live_w x @p live_h), @p out is that window's per-screen table
 * and @p out_index the element's segment, whose eyes are predicted now from its
 * segment DP (the table's own, as of that weave, when the DP cannot answer).
 *
 * The table is this client's own last weave's, else that of any present-owner
 * weaving the same window (the DisplayXR Browser locates from its browser
 * process and weaves from its GPU process: two sessions, one window); only a
 * table published within the last SVC_SEG_PUB_FRESH_NS counts.
 *
 * Cost: clients_mutex only, unless the element is on a non-primary screen
 * (then render_mutex too, for the fresh eyes). A window on one screen never
 * reaches the render thread's lock.
 *
 * @return true when the element is to be framed against out->seg[*out_index].
 */
bool
comp_d3d11_service_get_zone_weave_screen(struct xrt_system_compositor *xsysc,
                                         struct xrt_compositor *xc,
                                         const struct xrt_rect *zone,
                                         uint32_t live_w,
                                         uint32_t live_h,
                                         struct xrt_segment_metrics *out,
                                         uint32_t *out_index);

/*
 * XR_DXR_lift (ADR-042) — the v3 lift wire is served by the conversion core
 * (ipc_server_conv.h, ADR-053); the service compositor contributes its D3D11
 * glue (comp_d3d11_service_conv.h) and the lift-rect weave below.
 */

//! Value types: xrt_lift_weave_rect (xrt_lift.h).

/*!
 * Latch the lift-flagged rects of this client's NEXT weave submit
 * (XrWeaveSubmitLiftRectsDXR). Consumed — and cleared — by that submit. Each
 * rect's content is snapshotted into its stream and the stream's LATEST result
 * is woven at the rect's CURRENT position (flat until the first result).
 */
bool
comp_d3d11_service_lift_set_weave_rects(struct xrt_compositor *xc,
                                        uint64_t owner,
                                        uint32_t count,
                                        const struct xrt_lift_weave_rect *rects);

/*! @} */


#ifdef __cplusplus
}
#endif
