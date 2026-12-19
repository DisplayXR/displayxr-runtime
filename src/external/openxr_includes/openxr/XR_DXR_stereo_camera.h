// Copyright 2026, DisplayXR
// SPDX-License-Identifier: Apache-2.0
//
// PROVISIONAL — DXR is DisplayXR's Khronos-registered OpenXR author ID, but
// the XR_DXR_* extensions in this header are NOT yet registered in the
// Khronos OpenXR registry: extension numbers and XrStructureType values sit
// in a provisional experimental block (1004999xxx) pending official
// assignment. Extension names are expected to be stable; numeric values are
// not.
// See GOVERNANCE.md.
//
/*!
 * @file
 * @brief  Header for XR_DXR_stereo_camera extension
 * @author David Fattal
 * @ingroup external_openxr
 *
 * A display's STEREO CAMERA (usually the one its eye tracker looks through) as
 * a runtime-provided source (ADR-043). The vendor display plug-in produces
 * frames from its own stack without taking the device from the tracker; the
 * runtime service owns the camera, opens it once and fans every frame out to
 * each authorised stream; clients consume the newest frame over shared memory:
 *
 *   xrEnumerateStereoCamerasDXR(instance, systemId, 0, &n, NULL);   // + properties
 *   xrCreateStereoCameraStreamDXR(instance, &createInfo, &stream);
 *   xrStartStereoCameraStreamDXR(stream);                            // authorisation point
 *   xrGetStereoCameraStreamInfoDXR(stream, &info);   // chain XrStereoCameraStreamTransportDXR
 *   // map info's section once; per frame (wake on the per-stream wake handle):
 *   if (xrAcquireStereoCameraFrameDXR(stream, &frame) == XR_SUCCESS) { read slot frame.slot }
 *
 * The frame is always ONE side-by-side image, 2*eyeWidth x eyeHeight, left eye
 * in the left half, never mirrored, never woven (showing it in 3D is the
 * weave path's job, ADR-007).
 *
 * Instance-level (a capture component has no session) and SERVICE-ONLY: an
 * in-process instance enumerates zero cameras. The service is the single owner
 * of each camera; an in-process runtime opening it too would recreate the
 * exclusive-device fight this extension exists to end.
 *
 * Scope: stereo pairs. Names and struct shapes are kept open for other camera
 * kinds (XrStereoCameraPropertiesDXR::viewCount, next chains), but v1 sources
 * are two-view side-by-side only.
 *
 * Privacy: frames bypass the OS camera stack, so the runtime gates them itself
 * (consent, foreground rule, in-use indicator, kill switch — spec §7).
 * xrStartStereoCameraStreamDXR and xrGetStereoCameraCalibrationDXR return
 * XR_ERROR_STEREO_CAMERA_CONSENT_REFUSED_DXR when the user / the stored
 * decision refused, XR_ERROR_STEREO_CAMERA_DISABLED_DXR when sharing is off,
 * XR_ERROR_PERMISSION_INSUFFICIENT when the OS camera privacy switch is off,
 * XR_ERROR_STEREO_CAMERA_BUSY_DXR when the source cannot be opened.
 *
 * Spec: docs/specs/extensions/XR_DXR_stereo_camera.md.
 *
 * Version history: 1 = initial (enumerate + state, calibration raw/rectified,
 * streams with start/stop, latest-wins acquire over a pinned 3-slot shared-
 * memory ring with per-stream wake handles, stream stats). 2 (R3) = consent
 * and privacy as built: XrStereoCameraClientInfoDXR (camera-only client
 * class), distinct refusal results (CONSENT_REFUSED / DISABLED / BUSY /
 * STREAM_ENDED), the state-changed and cameras-changed events are now
 * delivered, XrEventDataStereoCameraStreamEndedDXR, persistentId keyed with
 * a per-user secret. Everything appended; nothing renumbered. 3 =
 * XR_STEREO_CAMERA_CLIENT_DECLINE_DELEGATION_BIT_DXR (a consent-delegating
 * client opts out of delegation for one instance); delegating entries for a
 * user-writable executable path require a matching code signer (spec §7.1.1).
 * 4 = no struct change: the camera set is re-enumerated during a service run
 * (a camera that appears later is appended with a new cameraId; one that
 * disappears stays listed, UNAVAILABLE, with its cameraId and index) and
 * XrEventDataStereoCamerasChangedDXR is now delivered to every instance that
 * enumerated, whenever the set or a camera's displayName / platformDeviceHint
 * changes.
 * 5 = XrStereoCameraDisplayDXR, chained on XrStereoCameraPropertiesDXR::next:
 * the XrDisplayDXR::displayId of the screen a camera belongs to (0 = not
 * known). A change of it is reported like a displayName change. Nothing in
 * XrStereoCameraPropertiesDXR changes size.
 * 6 - 10: see the comment on XR_DXR_stereo_camera_SPEC_VERSION below (8 = capture
 * modes, controls + capture state, stills; 9 = GPU-buffer frame delivery; 10 =
 * D3D11 texture delivery).
 */
#ifndef XR_DXR_STEREO_CAMERA_H
#define XR_DXR_STEREO_CAMERA_H 1

#include <openxr/openxr.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XR_DXR_stereo_camera 1
// 6 = XR_STEREO_CAMERA_STREAM_END_REASON_SOURCE_BUSY_DXR (appended, nothing renumbered):
//     a started stream whose source cannot START -- the device is held by another
//     process, errors on its first read, or (UVC) delivers nothing within 5 s of
//     opening -- ends with this reason instead of staying started at 0 fps; the camera
//     reads UNAVAILABLE and a new start is XR_ERROR_STEREO_CAMERA_BUSY_DXR until the
//     service's retry succeeds (runtime #2221).
// 7 = XR_STEREO_CAMERA_RECTIFIABLE_BIT_DXR (appended): set exactly when a RECTIFIED
//     stream of this camera will deliver rectified frames, so a consumer that takes
//     only rectified frames (a browser) can leave the camera out of its list before
//     any calibration query or stream start. CALIBRATED alone does not imply it: a
//     calibrated pair whose geometry the service's rectifier rejected is RAW-only.
//     Also XrStereoCameraOrientationDXR (appended), chained on
//     XrStereoCameraPropertiesDXR::next: the clockwise turn that makes the published
//     frame upright in the device's NATURAL orientation (Camera2 SENSOR_ORIENTATION
//     semantics), or XR_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN_DXR.
// 8 = a camera app, not only a call (appended, nothing renumbered, no struct changes
//     size): capture MODES (xrEnumerateStereoCameraModesDXR + XrStereoCameraStreamModeInfoDXR
//     chained on the stream create info and on the calibration query), CONTROLS
//     (XrStereoCameraControlCapabilitiesDXR on the properties, xrSetStereoCameraControlsDXR /
//     xrReleaseStereoCameraControlsDXR, XR_ERROR_STEREO_CAMERA_CONTROL_HELD_DXR) with the
//     per-frame XrStereoCameraCaptureResultDXR, and STILLS (xrRequestStereoCameraStillDXR,
//     the still-ready / still-failed events, xrAcquireStereoCameraStillDXR /
//     xrReleaseStereoCameraStillDXR over a read-only shared-memory section), and
//     XrStereoCameraVerticalRefinementDXR (the online row-alignment correction, for a
//     consumer that rectifies RAW frames itself), and XrStereoCameraCalibrationDXR::source
//     (XrStereoCameraCalibrationSourceDXR: FACTORY / MEASURED / UNKNOWN, in the struct's
//     former tail padding, so its 64-bit size is unchanged).
// 9 = GPU-buffer frame delivery (appended, nothing renumbered, no struct changes size;
//     spec §5.10): a stream created with XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_DXR
//     gets each frame as one AHardwareBuffer per eye (XrStereoCameraFrameHardwareBuffersDXR
//     chained on the frame), HELD until xrReleaseStereoCameraFrameDXR (optional release
//     sync_file), at most maxHeldFrames at a time. Availability is PER CAMERA: the
//     AHARDWAREBUFFER bit in XrStereoCameraPropertiesDXR::supportedTransports (+
//     XrStereoCameraHardwareBufferCapabilitiesDXR); extensionVersion >= 9 alone promises
//     nothing. A request the runtime cannot serve falls back to SHARED_MEMORY at start
//     (XrStereoCameraStreamHardwareBufferInfoDXR says why); a stream that loses the GPU
//     path mid-run ends with XR_STEREO_CAMERA_STREAM_END_REASON_TRANSPORT_LOST_DXR.
// 10 = D3D11 texture delivery on Windows (appended, nothing renumbered, no struct changes
//     size): a stream created with XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_DXR gets its
//     frames in three shared D3D11 textures with a ready fence and a release fence
//     (XrStereoCameraStreamD3D11TexturesDXR on the stream info, XrStereoCameraFrameD3D11TextureDXR
//     on each frame), on the adapter the client names (XrStereoCameraStreamD3D11InfoDXR).
//     Offered where supportedTransports has the D3D11_TEXTURE bit; a request the runtime
//     cannot serve falls back to SHARED_MEMORY at start.
#define XR_DXR_stereo_camera_SPEC_VERSION 10
#define XR_DXR_STEREO_CAMERA_EXTENSION_NAME "XR_DXR_stereo_camera"

// Reserved 1004999300..319 (relocated from 290..309 on the post-lift rebase: 290 was taken by XR_DXR_weave v14). Allocation registry: README.md in this directory.
#define XR_TYPE_STEREO_CAMERA_PROPERTIES_DXR                ((XrStructureType)1004999300)
#define XR_TYPE_STEREO_CAMERA_CALIBRATION_DXR               ((XrStructureType)1004999301)
#define XR_TYPE_STEREO_CAMERA_STREAM_CREATE_INFO_DXR        ((XrStructureType)1004999302)
#define XR_TYPE_STEREO_CAMERA_FRAME_DXR                     ((XrStructureType)1004999303)
#define XR_TYPE_STEREO_CAMERA_STREAM_INFO_DXR               ((XrStructureType)1004999304)
#define XR_TYPE_STEREO_CAMERA_STREAM_TRANSPORT_DXR          ((XrStructureType)1004999305)
#define XR_TYPE_STEREO_CAMERA_STREAM_STATS_DXR              ((XrStructureType)1004999306)
#define XR_TYPE_EVENT_DATA_STEREO_CAMERA_STATE_CHANGED_DXR  ((XrStructureType)1004999307)
#define XR_TYPE_EVENT_DATA_STEREO_CAMERAS_CHANGED_DXR       ((XrStructureType)1004999308)
//! XrObjectType of an XrStereoCameraStreamDXR (debug-utils naming).
#define XR_OBJECT_TYPE_STEREO_CAMERA_STREAM_DXR             ((XrObjectType)1004999309)
//! SUCCESS-class result: no frame newer than the last one this stream acquired.
//! Not an error — keep showing the previous frame.
#define XR_STEREO_CAMERA_FRAME_NOT_READY_DXR                ((XrResult)1004999310)
// Spec v2 (R3) — appended, never renumbered.
//! Chain on XrInstanceCreateInfo to declare a camera-only client (spec §2a).
#define XR_TYPE_STEREO_CAMERA_CLIENT_INFO_DXR               ((XrStructureType)1004999311)
//! ERROR: the user (or the stored per-app decision) refused this executable the
//! 3D camera (spec §7.1). Retryable after consent; a browser maps it to
//! NotAllowedError. Distinct from XR_ERROR_PERMISSION_INSUFFICIENT, which is
//! the OS camera privacy switch.
#define XR_ERROR_STEREO_CAMERA_CONSENT_REFUSED_DXR          ((XrResult)-1004999312)
//! ERROR: camera sharing is off — the user's "Share the 3D camera with apps"
//! toggle or the DXR_STEREO_CAMERA=0 kill switch (spec §7.4).
#define XR_ERROR_STEREO_CAMERA_DISABLED_DXR                 ((XrResult)-1004999313)
//! ERROR: the source cannot be opened right now (the plug-in reported the
//! device unavailable); a browser maps it to NotReadableError. Retry later.
#define XR_ERROR_STEREO_CAMERA_BUSY_DXR                     ((XrResult)-1004999314)
//! A stream the SERVICE ended (user kill switch, revocation, source removed).
#define XR_TYPE_EVENT_DATA_STEREO_CAMERA_STREAM_ENDED_DXR   ((XrStructureType)1004999315)
//! ERROR: this stream was ended by the service (see the STREAM_ENDED event);
//! destroy it and create a new one.
#define XR_ERROR_STEREO_CAMERA_STREAM_ENDED_DXR             ((XrResult)-1004999316)
// Spec v5 (#1961) — appended.
//! Chain on XrStereoCameraPropertiesDXR::next: which display the camera belongs to.
#define XR_TYPE_STEREO_CAMERA_DISPLAY_DXR                   ((XrStructureType)1004999317)
// Spec v7 — appended.
//! Chain on XrStereoCameraPropertiesDXR::next: how the published frame is turned.
#define XR_TYPE_STEREO_CAMERA_ORIENTATION_DXR               ((XrStructureType)1004999318)
//! XrStereoCameraOrientationDXR::frameOrientationDegrees when the runtime does
//! not know the frame orientation. Pre-set it before enumerating (a runtime older
//! than v7 leaves the struct untouched): 0 is a real value.
#define XR_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN_DXR      0xFFFFFFFFu
// Spec v8 — appended (319 closes the 310-319 decade; the rest is 1004999460-469).
//! Output of xrEnumerateStereoCameraModesDXR: one capture mode.
#define XR_TYPE_STEREO_CAMERA_MODE_DXR                      ((XrStructureType)1004999319)
//! Chain on XrStereoCameraStreamCreateInfoDXR (the stream's mode) or on
//! XrStereoCameraCalibrationDXR (calibration of frames of that mode).
#define XR_TYPE_STEREO_CAMERA_STREAM_MODE_INFO_DXR          ((XrStructureType)1004999460)
//! Chain on XrStereoCameraPropertiesDXR::next: focus / exposure capabilities.
#define XR_TYPE_STEREO_CAMERA_CONTROL_CAPABILITIES_DXR      ((XrStructureType)1004999461)
#define XR_TYPE_STEREO_CAMERA_CONTROLS_DXR                  ((XrStructureType)1004999462)
//! Chain on XrStereoCameraFrameDXR::next or XrStereoCameraStillDXR::next.
#define XR_TYPE_STEREO_CAMERA_CAPTURE_RESULT_DXR            ((XrStructureType)1004999463)
#define XR_TYPE_STEREO_CAMERA_STILL_REQUEST_DXR             ((XrStructureType)1004999464)
#define XR_TYPE_STEREO_CAMERA_STILL_DXR                     ((XrStructureType)1004999465)
#define XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_READY_DXR    ((XrStructureType)1004999466)
#define XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_FAILED_DXR   ((XrStructureType)1004999467)
//! ERROR: another stream holds this camera's controls (spec §5.6). Retry after
//! that stream releases them, stops or ends.
#define XR_ERROR_STEREO_CAMERA_CONTROL_HELD_DXR             ((XrResult)-1004999468)
// 1004999469 is held back for the still's AHardwareBuffer transport (spec §5.7, next step).
//! Chain on XrStereoCameraCalibrationDXR::next: the online vertical-alignment
//! refinement in force, for a consumer that rectifies RAW frames itself (§5.9).
#define XR_TYPE_STEREO_CAMERA_VERTICAL_REFINEMENT_DXR       ((XrStructureType)1004999470)
// Spec v9 — appended (1004999471-479; 469 stays held back for the still's AHardwareBuffer transport).
//! Chain on XrStereoCameraPropertiesDXR::next: what GPU-buffer delivery the camera offers.
#define XR_TYPE_STEREO_CAMERA_HARDWARE_BUFFER_CAPABILITIES_DXR ((XrStructureType)1004999471)
//! Chain on XrStereoCameraStreamInfoDXR::next: whether a started stream got GPU buffers, and its limits.
#define XR_TYPE_STEREO_CAMERA_STREAM_HARDWARE_BUFFER_INFO_DXR  ((XrStructureType)1004999472)
//! Chain on XrStereoCameraFrameDXR::next (REQUIRED on an AHARDWAREBUFFER stream): the frame's buffers.
#define XR_TYPE_STEREO_CAMERA_FRAME_HARDWARE_BUFFERS_DXR       ((XrStructureType)1004999473)
//! Input of xrReleaseStereoCameraFrameDXR.
#define XR_TYPE_STEREO_CAMERA_FRAME_RELEASE_INFO_DXR           ((XrStructureType)1004999474)
// Spec v10 (appended, 1004999475-477).
//! Chain on XrStereoCameraStreamCreateInfoDXR::next: the adapter a D3D11_TEXTURE stream's textures live on.
#define XR_TYPE_STEREO_CAMERA_STREAM_D3D11_INFO_DXR            ((XrStructureType)1004999475)
//! Chain on XrStereoCameraStreamInfoDXR::next: a D3D11_TEXTURE stream's textures and fences.
#define XR_TYPE_STEREO_CAMERA_STREAM_D3D11_TEXTURES_DXR        ((XrStructureType)1004999476)
//! Chain on XrStereoCameraFrameDXR::next: the ready-fence value of a D3D11_TEXTURE frame.
#define XR_TYPE_STEREO_CAMERA_FRAME_D3D11_TEXTURE_DXR          ((XrStructureType)1004999477)

//! Size of XrStereoCameraPropertiesDXR::persistentId, NUL included.
#define XR_STEREO_CAMERA_PERSISTENT_ID_MAX_SIZE_DXR 64
//! Size of XrStereoCameraPropertiesDXR::displayName, NUL included.
#define XR_STEREO_CAMERA_DISPLAY_NAME_MAX_SIZE_DXR 128
//! Size of XrStereoCameraPropertiesDXR::platformDeviceHint, NUL included.
#define XR_STEREO_CAMERA_PLATFORM_HINT_MAX_SIZE_DXR 256
//! Slots in a stream's shared-memory ring (latest + pinned + one to write).
#define XR_STEREO_CAMERA_RING_SLOTS_DXR 3
//! Spec v9: XrStereoCameraFrameDXR::slot of a frame delivered as hardware buffers (no ring slot).
#define XR_STEREO_CAMERA_SLOT_NONE_DXR 0xFFFFFFFFu

XR_DEFINE_HANDLE(XrStereoCameraStreamDXR)

typedef XrFlags64 XrStereoCameraFlagsDXR;
//! The camera is the eye tracker's; frames exist only while tracking runs.
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_SHARED_WITH_EYE_TRACKING_BIT_DXR = 0x00000001;
//! The camera faces the user (a 3D display's front camera).
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_USER_FACING_BIT_DXR = 0x00000002;
//! Calibration of THIS camera's device is available. RECTIFIED output is
//! promised by XR_STEREO_CAMERA_RECTIFIABLE_BIT_DXR, not by this bit (spec v7).
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_CALIBRATED_BIT_DXR = 0x00000004;
//! The source already delivers a rectified pair.
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_NATIVELY_RECTIFIED_BIT_DXR = 0x00000008;
//! Luma only (an IR / grey tracking sensor).
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_MONOCHROME_BIT_DXR = 0x00000010;
//! Spec v7: a RECTIFIED stream delivers rectified frames (natively rectified, or
//! the service rectifies it). Set by the runtime, never by a plug-in.
static const XrStereoCameraFlagsDXR XR_STEREO_CAMERA_RECTIFIABLE_BIT_DXR = 0x00000020;
//! 0x00000040 is RESERVED for XR_STEREO_CAMERA_APP_CONTENT_BIT_DXR, defined by the
//! dependent extension XR_DXR_app_share (ADR-061): never assign it here.

typedef enum XrStereoCameraStateDXR {
    //! Frames flowing, or will flow on start.
    XR_STEREO_CAMERA_STATE_AVAILABLE_DXR = 1,
    //! Source up, no frame yet (tracker warming up).
    XR_STEREO_CAMERA_STATE_WAITING_DXR = 2,
    //! Temporarily no frames: tracker stopped, privacy lock, session locked.
    XR_STEREO_CAMERA_STATE_SUSPENDED_DXR = 3,
    //! Failed / removed.
    XR_STEREO_CAMERA_STATE_UNAVAILABLE_DXR = 4,
    XR_STEREO_CAMERA_STATE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraStateDXR;

typedef enum XrStereoCameraOutputDXR {
    //! Parallel pair, zero disparity at infinity, no convergence shear. Needs
    //! CALIBRATED or NATIVELY_RECTIFIED.
    XR_STEREO_CAMERA_OUTPUT_RECTIFIED_DXR = 1,
    //! The source's pixels as delivered (native clients only; never web pages).
    XR_STEREO_CAMERA_OUTPUT_RAW_DXR = 2,
    XR_STEREO_CAMERA_OUTPUT_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraOutputDXR;

typedef enum XrStereoCameraFormatDXR {
    XR_STEREO_CAMERA_FORMAT_GRAY8_DXR = 1,
    //! A MONOCHROME source in NV12 is luma + neutral (128) chroma.
    XR_STEREO_CAMERA_FORMAT_NV12_DXR = 2,
    XR_STEREO_CAMERA_FORMAT_BGRA8_DXR = 3,
    XR_STEREO_CAMERA_FORMAT_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraFormatDXR;

typedef enum XrStereoCameraTransportDXR {
    //! Required; every platform.
    XR_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY_DXR = 1,
    //! Optional (Windows). Spec v10: three shared D3D11 textures + fences per stream
    //! (XrStereoCameraStreamD3D11TexturesDXR). Offered exactly where a camera's
    //! supportedTransports has XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_BIT_DXR.
    XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_DXR = 2,
    //! Optional (Android). Spec v9: one AHardwareBuffer per eye per frame, held until
    //! xrReleaseStereoCameraFrameDXR (spec §5.10). Offered exactly where a camera's
    //! supportedTransports has XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_BIT_DXR.
    XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_DXR = 3,
    XR_STEREO_CAMERA_TRANSPORT_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraTransportDXR;

typedef enum XrStereoCameraDistortionModelDXR {
    XR_STEREO_CAMERA_DISTORTION_NONE_DXR = 0,
    //! OpenCV k1 k2 p1 p2 k3.
    XR_STEREO_CAMERA_DISTORTION_RADTAN5_DXR = 1,
    //! + k4 k5 k6 (rational).
    XR_STEREO_CAMERA_DISTORTION_RADTAN8_DXR = 2,
    //! Fisheye (Kannala-Brandt k1..k4).
    XR_STEREO_CAMERA_DISTORTION_KB4_DXR = 3,
    XR_STEREO_CAMERA_DISTORTION_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraDistortionModelDXR;

//! Spec v8: where the numbers of an XrStereoCameraCalibrationDXR come from.
typedef enum XrStereoCameraCalibrationSourceDXR {
    //! Not known or not reported (also every runtime or plug-in that predates the field).
    XR_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN_DXR = 0,
    //! Written once at manufacture (a factory block stored on the device).
    XR_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY_DXR = 1,
    //! Measured later on this unit (a calibration tool, a served per-unit record).
    XR_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED_DXR = 2,
    XR_STEREO_CAMERA_CALIBRATION_SOURCE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraCalibrationSourceDXR;

//! One bit per XrStereoCameraFormatDXR value: bit (1 << value).
typedef XrFlags64 XrStereoCameraFormatFlagsDXR;
static const XrStereoCameraFormatFlagsDXR XR_STEREO_CAMERA_FORMAT_GRAY8_BIT_DXR = 0x00000002;
static const XrStereoCameraFormatFlagsDXR XR_STEREO_CAMERA_FORMAT_NV12_BIT_DXR = 0x00000004;
static const XrStereoCameraFormatFlagsDXR XR_STEREO_CAMERA_FORMAT_BGRA8_BIT_DXR = 0x00000008;

//! One bit per XrStereoCameraTransportDXR value: bit (1 << value).
typedef XrFlags64 XrStereoCameraTransportFlagsDXR;
static const XrStereoCameraTransportFlagsDXR XR_STEREO_CAMERA_TRANSPORT_SHARED_MEMORY_BIT_DXR = 0x00000002;
static const XrStereoCameraTransportFlagsDXR XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_BIT_DXR = 0x00000004;
static const XrStereoCameraTransportFlagsDXR XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_BIT_DXR = 0x00000008;

/*!
 * One camera, as enumerated. @c cameraId is valid for the service's lifetime
 * and never reused for another camera within it. Spec v4: a camera keeps its
 * index and cameraId across re-enumerations; one its source no longer lists
 * stays in the list as UNAVAILABLE (never renumbering the others).
 */
typedef struct XrStereoCameraPropertiesDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    uint64_t cameraId;
    //! Stable per (device, consumer executable); never the raw serial (spec §7.5).
    char persistentId[XR_STEREO_CAMERA_PERSISTENT_ID_MAX_SIZE_DXR];
    //! Plug-in supplied, human-readable ("Built-in 3D camera").
    char displayName[XR_STEREO_CAMERA_DISPLAY_NAME_MAX_SIZE_DXR];
    //! The OS's id of the physical device this source reads, "" if none — so a
    //! capture stack can hide the raw (busy) duplicate.
    char platformDeviceHint[XR_STEREO_CAMERA_PLATFORM_HINT_MAX_SIZE_DXR];
    XrStereoCameraFlagsDXR flags;
    XrStereoCameraStateDXR state;
    //! Views in the source. Always 2 in spec v1 (reserved for other camera kinds).
    uint32_t viewCount;
    //! Native per-eye size (e.g. 640x480).
    XrExtent2Di eyeExtent;
    //! The highest rate the source delivers, Hz: the higher of the vendor's
    //! value and the rate the runtime measured once the source has run;
    //! 0 = not known yet.
    float maxFrameRate;
    //! |T| of the pair, millimetres; 0 if uncalibrated.
    float baselineMm;
    //! Per eye, rectified, degrees; 0 if uncalibrated.
    float horizontalFovDeg;
    XrStereoCameraFormatFlagsDXR supportedFormats;
    XrStereoCameraTransportFlagsDXR supportedTransports;
} XrStereoCameraPropertiesDXR;

/*!
 * Spec v5: chain on XrStereoCameraPropertiesDXR::next to learn which display a
 * camera is built into or mounted on, e.g. to offer "the camera on this screen"
 * or to group cameras per screen. Filled by xrEnumerateStereoCamerasDXR; a
 * runtime older than v5 leaves it untouched, so set displayId to 0 first.
 */
typedef struct XrStereoCameraDisplayDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_DISPLAY_DXR
    void* XR_MAY_ALIAS next;
    //! The XrDisplayDXR::displayId (XR_DXR_display_info v22) of that display,
    //! or 0 when it is not known or the camera belongs to no display (e.g. a
    //! plain stereo webcam). Re-enumerate after a topology change, as for
    //! xrEnumerateDisplaysDXR.
    uint64_t displayId;
} XrStereoCameraDisplayDXR;

/*!
 * Spec v7: chain on XrStereoCameraPropertiesDXR::next to learn how the published
 * side-by-side frame is turned relative to the device. Filled by
 * xrEnumerateStereoCamerasDXR.
 *
 * frameOrientationDegrees is 0, 90, 180 or 270: the CLOCKWISE rotation that makes
 * the published frame (the whole side-by-side image) upright in the device's
 * NATURAL orientation (display rotation 0) — Camera2's SENSOR_ORIENTATION meaning,
 * applied to the frame as delivered. It is fixed per camera and never follows the
 * current display rotation; a consumer composes that itself. A frame already
 * upright in the natural orientation reports 0.
 *
 * XR_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN_DXR = the runtime does not know (the
 * source did not say). The consumer MUST set frameOrientationDegrees to
 * XR_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN_DXR before the call: a runtime older
 * than v7 leaves the struct untouched, and a zero-initialised struct would then
 * read as "upright in the natural orientation".
 */
typedef struct XrStereoCameraOrientationDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_ORIENTATION_DXR
    void* XR_MAY_ALIAS next;
    uint32_t frameOrientationDegrees;
} XrStereoCameraOrientationDXR;

typedef struct XrStereoCameraIntrinsicsDXR {
    //! The image these numbers describe (per eye).
    XrExtent2Di imageExtent;
    float fx, fy, cx, cy;
    XrStereoCameraDistortionModelDXR model;
    float coefficients[8];
} XrStereoCameraIntrinsicsDXR;

typedef struct XrStereoCameraCalibrationDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    //! IN: which output the numbers should describe.
    XrStereoCameraOutputDXR output;
    //! RAW: native + distortion. RECTIFIED: post-rectification, model NONE, equal fy/cy.
    XrStereoCameraIntrinsicsDXR eye[2];
    /*!
     * The pose of the RIGHT camera expressed in the LEFT camera's frame, metres,
     * both frames OpenCV camera frames (+x right in the image, +y down, +z
     * forward). As a transform it maps right-camera coordinates INTO left-camera
     * coordinates (x_L = R_q x_R + C) — read the name as "right, relative to
     * left", NOT as the "aFromB maps B into A" convention, which it is the
     * inverse of. The numbers are fixed (shipped consumers depend on them). With
     * R_q = the rotation matrix of `orientation` and C = `position`:
     *   - the right camera's centre, in the left frame:    C
     *   - a point x_L in the left frame, in the right frame: x_R = R_q^T (x_L - C)
     *     (= OpenCV stereoCalibrate's x_R = R x_L + T with R = R_q^T, T = -R_q^T C,
     *     in metres; T in mm is 1000x that).
     * RAW: the pair's calibrated extrinsics. RECTIFIED: identity orientation and
     * C = (+baselineMm/1000, 0, 0). Example: a pair whose right lens sits to the
     * right of the left one, as on the tablet, reads C.x = +baseline > 0.
     */
    XrPosef rightFromLeft;
    float baselineMm;
    /*!
     * Spec v8, OUT: where the calibration these numbers derive from comes from,
     * RAW and RECTIFIED alike. A change of it moves calibrationGeneration. It
     * occupies what was the struct's tail padding: sizeof is unchanged on 64-bit
     * targets, and a runtime older than v8 leaves it as the app set it (set it to
     * UNKNOWN before the call).
     */
    XrStereoCameraCalibrationSourceDXR source;
} XrStereoCameraCalibrationDXR;

typedef XrFlags64 XrStereoCameraVerticalRefinementFlagsDXR;
//! The estimate was fitted on this camera's own frames (at least one window);
//! clear = no measurement yet, refinement off, or a camera the runtime does not
//! rectify (natively rectified / uncalibrated): every other field then reads 0
//! except rectifyingRotation, which is identity.
#define XR_STEREO_CAMERA_VERTICAL_REFINEMENT_VALID_BIT_DXR 0x00000001
//! Spec v9 §5.10.5: the refinement cannot measure this camera right now (its frames
//! are delivered in GPU-only buffers). Independent of VALID: with VALID the fields
//! are the last fit, still in force; without it nothing was fitted before the pause.
#define XR_STEREO_CAMERA_VERTICAL_REFINEMENT_PAUSED_BIT_DXR 0x00000002

/*!
 * Spec v8 §5.9 — chain on XrStereoCameraCalibrationDXR::next (either output; also
 * on the calibration chained to a still): the runtime's online vertical-alignment
 * correction, for a consumer that rectifies RAW frames itself. RECTIFIED frames
 * already carry it. Its changes move calibrationGeneration.
 *
 * Defined in the runtime's rectified frame: eye e's raw rays rotated by
 * rectifyingRotation[e] (OpenCV stereoRectify's R1 / R2 from the RAW calibration,
 * zero disparity, any alpha — the crop does not change them). In that frame's
 * normalised coordinates (x, y) = (X/Z, Y/Z) the uncorrected pair leaves the RIGHT
 * eye's rows displaced from the LEFT eye's by
 *   D(y) = verticalOffset + verticalSlope * y        (right minus left, +y down).
 * Apply it split symmetrically: the corrected output row y of eye e samples the
 * uncorrected rectified row
 *   y_src = y * (1 + s_e * verticalSlope / 2) + s_e * verticalOffset / 2,
 * s_left = -1, s_right = +1 (x unchanged). Normalised units need no rescaling
 * between modes; pixels at another size are D * f of that size. In pixels about
 * a rectified principal row cy: dy(v) = f * verticalOffset + verticalSlope * (v - cy),
 * pixel centres at integers (OpenCV).
 */
typedef struct XrStereoCameraVerticalRefinementDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_VERTICAL_REFINEMENT_DXR
    void* XR_MAY_ALIAS next;
    XrStereoCameraVerticalRefinementFlagsDXR flags;
    float verticalOffset; //!< normalised rectified units (radians, small-angle)
    float verticalSlope;  //!< dimensionless (pixels per pixel)
    //! Rectified-from-raw rotation per eye: ray_rect = R(q[e]) * ray_raw[e].
    XrQuaternionf rectifyingRotation[2];
    //! The per-eye rectified size and focal length (px) the estimate was measured at.
    XrExtent2Di measuredEyeExtent;
    float measuredFocalLength;
    //! Signed median dy (right - left, measured px) of the latest fitted window, on frames
    //! carrying the correction in force THEN: after the first update it is the uncorrected
    //! misalignment, afterwards the residual (|residualPx| <= 0.2 = converged).
    float residualPx;
    uint32_t matchCount;  //!< row matches in the latest fitted window (>= 50 to fit)
    uint32_t windowCount; //!< fitted windows since the camera was set up (or recalibrated)
    uint32_t updateCount; //!< corrections applied since then
} XrStereoCameraVerticalRefinementDXR;

typedef struct XrStereoCameraStreamCreateInfoDXR {
    XrStructureType type;
    const void* XR_MAY_ALIAS next;
    uint64_t cameraId;
    XrStereoCameraOutputDXR output;
    XrStereoCameraFormatDXR format;
    XrStereoCameraTransportDXR transport;
    //! <= 0 = the source's rate; the service decimates, never interpolates.
    float maxFrameRate;
} XrStereoCameraStreamCreateInfoDXR;

/*!
 * The shared-memory ring of a started stream (chained on
 * XrStereoCameraStreamInfoDXR). Handles are NEW handles duplicated into the
 * caller (Windows HANDLE / POSIX fd): the caller closes them. The section is
 * read-only for the caller.
 */
typedef struct XrStereoCameraStreamTransportDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    uint64_t sectionHandle;
    uint64_t sectionSize;
    uint32_t slotCount;
    uint64_t slotStride;
    //! Per-stream wake handle, signalled once per published frame. Windows: an
    //! auto-reset event (SYNCHRONIZE access). POSIX: the read end of a
    //! non-blocking pipe — one byte per frame; drain it before acquiring.
    uint64_t wakeHandle;
} XrStereoCameraStreamTransportDXR;

typedef struct XrStereoCameraStreamInfoDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    //! Full SBS extent (2*eyeWidth x eyeHeight).
    XrExtent2Di extent;
    XrStereoCameraFormatDXR format;
    XrStereoCameraOutputDXR output;
    XrStereoCameraTransportDXR transport;
    //! The effective delivery cap, Hz.
    float maxFrameRate;
} XrStereoCameraStreamInfoDXR;

typedef struct XrStereoCameraFrameDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    //! Source frame counter, monotonic from 1; gaps = frames this stream missed.
    uint64_t frameIndex;
    //! Ring slot holding it; PINNED (byte-stable) until this stream's next acquire.
    uint32_t slot;
    XrExtent2Di extent;
    XrStereoCameraFormatDXR format;
    //! Plane pitches in bytes (NV12: Y, UV; single-plane formats: [0]).
    uint32_t rowPitch[2];
    //! Byte offsets of the planes inside the slot.
    uint64_t planeOffset[2];
    XrTime captureTime;
    //! TRUE = sensor/exposure time; FALSE = arrival time at the plug-in.
    XrBool32 captureTimeIsExposure;
    //! What this frame is (RAW when rectification is unavailable).
    XrStereoCameraOutputDXR output;
    //! Bumps when calibration/rectification changed; re-query calibration.
    uint32_t calibrationGeneration;
} XrStereoCameraFrameDXR;

typedef struct XrStereoCameraStreamStatsDXR {
    XrStructureType type;
    void* XR_MAY_ALIAS next;
    //! Rate the source delivered to the service, Hz (exponential average).
    float sourceFrameRate;
    //! Rate published to THIS stream after decimation, Hz.
    float deliveredFrameRate;
    uint64_t framesPublished;
    //! Frames published but superseded before this stream acquired them.
    uint64_t framesSkipped;
    uint64_t framesAcquired;
    //! Mean plug-in-timestamp -> publish latency, ns.
    uint64_t meanLatencyNs;
} XrStereoCameraStreamStatsDXR;

typedef struct XrEventDataStereoCameraStateChangedDXR {
    XrStructureType type;
    const void* XR_MAY_ALIAS next;
    uint64_t cameraId;
    XrStereoCameraStateDXR state;
} XrEventDataStereoCameraStateChangedDXR;

//! Spec v4: delivered (to every instance that enumerated) when a camera was
//! added, disappeared / came back, or changed its labels — re-enumerate.
typedef struct XrEventDataStereoCamerasChangedDXR {
    XrStructureType type;
    const void* XR_MAY_ALIAS next;
} XrEventDataStereoCamerasChangedDXR;

/*
 * Spec v2 (R3): client declaration, service-ended streams.
 */

typedef XrFlags64 XrStereoCameraClientFlagsDXR;
//! This instance is a CAMERA-ONLY consumer: it will never create a session, and
//! it is not a panel owner even if its executable also runs an XR_DXR_weave
//! present-owner (a browser's video-capture utility process). The service
//! admits it as the CAMERA_CONSUMER client class, outside the present-owner
//! quota. A hybrid runtime routes such an instance to the service (an
//! in-process instance has no cameras).
static const XrStereoCameraClientFlagsDXR XR_STEREO_CAMERA_CLIENT_CONSUMER_ONLY_BIT_DXR = 0x00000001;
//! The client asks the runtime NOT to treat it as a consent-delegating client for this
//! instance (e.g. it runs with automation / auto-grant switches that bypass its own
//! permission prompt). The runtime then requires a stored decision or its own prompt.
static const XrStereoCameraClientFlagsDXR XR_STEREO_CAMERA_CLIENT_DECLINE_DELEGATION_BIT_DXR = 0x00000002;

/*!
 * Chain on XrInstanceCreateInfo (the extension must be in enabledExtensionNames).
 */
typedef struct XrStereoCameraClientInfoDXR {
    XrStructureType type;
    const void* XR_MAY_ALIAS next;
    XrStereoCameraClientFlagsDXR flags;
} XrStereoCameraClientInfoDXR;

typedef enum XrStereoCameraStreamEndReasonDXR {
    //! The user stopped camera sharing from the runtime's tray / menu bar.
    XR_STEREO_CAMERA_STREAM_END_REASON_USER_STOPPED_DXR = 1,
    //! Camera sharing was switched off (user toggle or kill switch).
    XR_STEREO_CAMERA_STREAM_END_REASON_DISABLED_DXR = 2,
    //! The camera is gone (plug-in removed it / the service is shutting it down).
    XR_STEREO_CAMERA_STREAM_END_REASON_SOURCE_LOST_DXR = 3,
    //! The source could not start (the device is held by another process, errored on its
    //! first read, or never delivered a frame); the camera is UNAVAILABLE until the
    //! service's retry succeeds, and a new start is XR_ERROR_STEREO_CAMERA_BUSY_DXR meanwhile.
    XR_STEREO_CAMERA_STREAM_END_REASON_SOURCE_BUSY_DXR = 4,
    //! Spec v9: an AHARDWAREBUFFER stream whose camera can no longer deliver hardware
    //! buffers to it (a consumer the source cannot serve alongside started, the source's
    //! buffers became unusable). Create a new stream: its start falls back to SHARED_MEMORY
    //! if the GPU path is still unavailable (spec §5.10).
    XR_STEREO_CAMERA_STREAM_END_REASON_TRANSPORT_LOST_DXR = 5,
    XR_STEREO_CAMERA_STREAM_END_REASON_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraStreamEndReasonDXR;

/*!
 * The service ended @c stream (it is now stopped for good: acquire returns
 * XR_ERROR_STEREO_CAMERA_STREAM_ENDED_DXR). A consumer surfaces this as its
 * track ending, then destroys the handle; a new stream may be created and
 * started again later (subject to §7).
 */
typedef struct XrEventDataStereoCameraStreamEndedDXR {
    XrStructureType type;
    const void* XR_MAY_ALIAS next;
    XrStereoCameraStreamDXR stream;
    XrStereoCameraStreamEndReasonDXR reason;
} XrEventDataStereoCameraStreamEndedDXR;

/*
 * Spec v8: capture modes, controls, stills (spec §5.5 - §5.7).
 */

typedef XrFlags64 XrStereoCameraModeFlagsDXR;
//! The mode a stream gets without XrStereoCameraStreamModeInfoDXR; its eyeExtent equals
//! XrStereoCameraPropertiesDXR::eyeExtent. Exactly one mode carries it.
static const XrStereoCameraModeFlagsDXR XR_STEREO_CAMERA_MODE_DEFAULT_BIT_DXR = 0x00000001;
//! A stream may ask for this mode.
static const XrStereoCameraModeFlagsDXR XR_STEREO_CAMERA_MODE_STREAM_BIT_DXR = 0x00000002;
//! A still may be taken at this size.
static const XrStereoCameraModeFlagsDXR XR_STEREO_CAMERA_MODE_STILL_BIT_DXR = 0x00000004;

/*!
 * One capture mode (xrEnumerateStereoCameraModesDXR). Every mode of a camera
 * has the default mode's HORIZONTAL field of view about the same optical axis;
 * its vertical extent may differ (a centred vertical crop or extension, e.g. a
 * 4:3 mode beside a 16:9 default). One calibration therefore describes all of
 * them: scale by the width ratio, keep the principal point about the frame
 * centre (spec §5.5); xrGetStereoCameraCalibrationDXR returns it per mode.
 */
typedef struct XrStereoCameraModeDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_MODE_DXR
    void* XR_MAY_ALIAS next;
    //! Per-eye size; a frame of this mode is 2*width x height, side by side.
    XrExtent2Di eyeExtent;
    //! Highest rate the source runs this mode at, Hz; 0 = NOT KNOWN YET (a mode the source
    //! has not run: a device's own tables can be wrong). Once the mode has run, the runtime
    //! reports the measured rate here and in the stream's stats. A still-only mode: 0.
    float maxFrameRate;
    XrStereoCameraModeFlagsDXR flags;
} XrStereoCameraModeDXR;

/*!
 * Chain on XrStereoCameraStreamCreateInfoDXR::next to ask for a mode (eyeExtent
 * of a STREAM mode), or on XrStereoCameraCalibrationDXR::next to get the
 * calibration of frames of that per-eye size. Absent = the default mode, so a
 * v7 client is unchanged.
 */
typedef struct XrStereoCameraStreamModeInfoDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STREAM_MODE_INFO_DXR
    const void* XR_MAY_ALIAS next;
    XrExtent2Di eyeExtent;
} XrStereoCameraStreamModeInfoDXR;

//! Which controls (validity mask of XrStereoCameraControlsDXR, capability set).
typedef XrFlags64 XrStereoCameraControlFlagsDXR;
static const XrStereoCameraControlFlagsDXR XR_STEREO_CAMERA_CONTROL_FOCUS_MODE_BIT_DXR = 0x00000001;
static const XrStereoCameraControlFlagsDXR XR_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE_BIT_DXR = 0x00000002;
static const XrStereoCameraControlFlagsDXR XR_STEREO_CAMERA_CONTROL_METERING_POINT_BIT_DXR = 0x00000004;
static const XrStereoCameraControlFlagsDXR XR_STEREO_CAMERA_CONTROL_EXPOSURE_COMPENSATION_BIT_DXR = 0x00000008;

typedef enum XrStereoCameraFocusModeDXR {
    //! The source focuses by itself, continuously (the default of a source that focuses).
    XR_STEREO_CAMERA_FOCUS_MODE_CONTINUOUS_AUTO_DXR = 1,
    //! One focus search at the metering point, then hold (tap to focus).
    XR_STEREO_CAMERA_FOCUS_MODE_AUTO_ONCE_DXR = 2,
    //! Focus at focusDistanceDiopters.
    XR_STEREO_CAMERA_FOCUS_MODE_MANUAL_DXR = 3,
    //! Hold the current focus distance.
    XR_STEREO_CAMERA_FOCUS_MODE_LOCKED_DXR = 4,
    XR_STEREO_CAMERA_FOCUS_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraFocusModeDXR;

//! One bit per XrStereoCameraFocusModeDXR value: bit (1 << value).
typedef XrFlags64 XrStereoCameraFocusModeFlagsDXR;
static const XrStereoCameraFocusModeFlagsDXR XR_STEREO_CAMERA_FOCUS_MODE_CONTINUOUS_AUTO_BIT_DXR = 0x00000002;
static const XrStereoCameraFocusModeFlagsDXR XR_STEREO_CAMERA_FOCUS_MODE_AUTO_ONCE_BIT_DXR = 0x00000004;
static const XrStereoCameraFocusModeFlagsDXR XR_STEREO_CAMERA_FOCUS_MODE_MANUAL_BIT_DXR = 0x00000008;
static const XrStereoCameraFocusModeFlagsDXR XR_STEREO_CAMERA_FOCUS_MODE_LOCKED_BIT_DXR = 0x00000010;

typedef enum XrStereoCameraFocusCalibrationDXR {
    //! Focus distances are relative steps, not dioptres of the scene.
    XR_STEREO_CAMERA_FOCUS_CALIBRATION_UNCALIBRATED_DXR = 0,
    //! Dioptres, approximately (Camera2 APPROXIMATE).
    XR_STEREO_CAMERA_FOCUS_CALIBRATION_APPROXIMATE_DXR = 1,
    //! Dioptres, calibrated.
    XR_STEREO_CAMERA_FOCUS_CALIBRATION_CALIBRATED_DXR = 2,
    XR_STEREO_CAMERA_FOCUS_CALIBRATION_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraFocusCalibrationDXR;

/*!
 * Chain on XrStereoCameraPropertiesDXR::next. A camera without controls (and a
 * runtime older than v8, which leaves it untouched) reports
 * supportedControls == 0: zero-initialise it.
 */
typedef struct XrStereoCameraControlCapabilitiesDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_CONTROL_CAPABILITIES_DXR
    void* XR_MAY_ALIAS next;
    XrStereoCameraControlFlagsDXR supportedControls;
    XrStereoCameraFocusModeFlagsDXR supportedFocusModes;
    //! Nearest focus, dioptres (1 / metres); 0 = fixed focus.
    float minFocusDistanceDiopters;
    XrStereoCameraFocusCalibrationDXR focusDistanceCalibration;
    //! Exposure compensation range and step, EV; step 0 = no compensation.
    float exposureCompensationMinEv;
    float exposureCompensationMaxEv;
    float exposureCompensationStepEv;
    //! The focus distance the source holds when no focus control is set (a multi-lens
    //! source whose own autofocus cannot drive a pair picks a fixed one), dioptres; or
    //! XR_STEREO_CAMERA_FOCUS_DISTANCE_UNKNOWN_DXR when the source focuses by itself or
    //! does not say. Pre-set it to XR_STEREO_CAMERA_FOCUS_DISTANCE_UNKNOWN_DXR (0 is a
    //! real value: infinity). Occupies what was tail padding: the struct's size is
    //! unchanged.
    float defaultFocusDistanceDiopters;
} XrStereoCameraControlCapabilitiesDXR;

//! XrStereoCameraControlCapabilitiesDXR::defaultFocusDistanceDiopters when not a fixed distance / not known.
#define XR_STEREO_CAMERA_FOCUS_DISTANCE_UNKNOWN_DXR (-1.0f)

/*!
 * xrSetStereoCameraControlsDXR: only the fields whose bit is in validControls
 * change; the others keep their current value.
 */
typedef struct XrStereoCameraControlsDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_CONTROLS_DXR
    const void* XR_MAY_ALIAS next;
    XrStereoCameraControlFlagsDXR validControls;
    XrStereoCameraFocusModeDXR focusMode;
    //! MANUAL focus distance, dioptres; 0 = infinity.
    float focusDistanceDiopters;
    //! Metering / focus point, normalised in the LEFT eye of this stream's output
    //! (0,0 = top-left, 1,1 = bottom-right of the left half).
    XrVector2f meteringPoint;
    //! Exposure compensation, EV (rounded to the camera's step).
    float exposureCompensationEv;
} XrStereoCameraControlsDXR;

typedef enum XrStereoCameraFocusStateDXR {
    XR_STEREO_CAMERA_FOCUS_STATE_UNKNOWN_DXR = 0,
    XR_STEREO_CAMERA_FOCUS_STATE_SEARCHING_DXR = 1,
    XR_STEREO_CAMERA_FOCUS_STATE_LOCKED_DXR = 2,
    //! A fixed-focus lens.
    XR_STEREO_CAMERA_FOCUS_STATE_FIXED_DXR = 3,
    //! The last search did not converge (held where it ended).
    XR_STEREO_CAMERA_FOCUS_STATE_FAILED_DXR = 4,
    XR_STEREO_CAMERA_FOCUS_STATE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraFocusStateDXR;

//! Which fields of XrStereoCameraCaptureResultDXR hold values.
typedef XrFlags64 XrStereoCameraCaptureResultFlagsDXR;
static const XrStereoCameraCaptureResultFlagsDXR XR_STEREO_CAMERA_CAPTURE_RESULT_FOCUS_DISTANCE_BIT_DXR = 0x00000001;
static const XrStereoCameraCaptureResultFlagsDXR XR_STEREO_CAMERA_CAPTURE_RESULT_FOCUS_STATE_BIT_DXR = 0x00000002;
static const XrStereoCameraCaptureResultFlagsDXR XR_STEREO_CAMERA_CAPTURE_RESULT_EXPOSURE_TIME_BIT_DXR = 0x00000004;
static const XrStereoCameraCaptureResultFlagsDXR XR_STEREO_CAMERA_CAPTURE_RESULT_SENSITIVITY_BIT_DXR = 0x00000008;
static const XrStereoCameraCaptureResultFlagsDXR XR_STEREO_CAMERA_CAPTURE_RESULT_EYE_CAPTURE_TIMES_BIT_DXR = 0x00000010;

/*!
 * The capture state of one frame or still. Chain on XrStereoCameraFrameDXR::next
 * or XrStereoCameraStillDXR::next; zero-initialise it (a runtime older than v8
 * leaves it untouched: validFields 0 = nothing known).
 */
typedef struct XrStereoCameraCaptureResultDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_CAPTURE_RESULT_DXR
    void* XR_MAY_ALIAS next;
    XrStereoCameraCaptureResultFlagsDXR validFields;
    float focusDistanceDiopters;
    XrStereoCameraFocusStateDXR focusState;
    //! Exposure time, nanoseconds.
    XrDuration exposureTime;
    //! ISO arithmetic sensitivity.
    uint32_t sensitivityIso;
    //! Start of exposure of each eye (runtime clock, like captureTime). Only with
    //! EYE_CAPTURE_TIMES set, which a source sets only when it stamps each lens itself
    //! (a HAL that stamps both lenses identically leaves it clear). Equal or missing
    //! per-eye times are NOT evidence that the two lenses are synchronised.
    XrTime eyeCaptureTime[2];
} XrStereoCameraCaptureResultDXR;

/*!
 * xrRequestStereoCameraStillDXR. eyeExtent must be a STILL mode's, or {0, 0}
 * for the largest one. The still is delivered once, in its own section.
 */
typedef struct XrStereoCameraStillRequestDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STILL_REQUEST_DXR
    const void* XR_MAY_ALIAS next;
    XrExtent2Di eyeExtent;
    XrStereoCameraOutputDXR output;
    XrStereoCameraFormatDXR format;
} XrStereoCameraStillRequestDXR;

/*!
 * One delivered still (xrAcquireStereoCameraStillDXR). The section holds ONE
 * side-by-side image, left eye left. sectionHandle is a NEW read-only handle
 * (Windows HANDLE / POSIX fd) the caller closes; the mapping stays valid after
 * xrReleaseStereoCameraStillDXR (only the runtime's copy is freed). Chain
 * XrStereoCameraCaptureResultDXR for the capture state and
 * XrStereoCameraCalibrationDXR for the calibration of exactly these pixels
 * (its output field is overwritten with the still's).
 */
typedef struct XrStereoCameraStillDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STILL_DXR
    void* XR_MAY_ALIAS next;
    uint64_t requestId;
    //! Full SBS extent; may be smaller than asked (a tracking-shared camera, §6).
    XrExtent2Di extent;
    XrStereoCameraFormatDXR format;
    XrStereoCameraOutputDXR output;
    uint32_t rowPitch[2];
    uint64_t planeOffset[2];
    uint64_t sectionHandle;
    uint64_t sectionSize;
    XrTime captureTime;
    XrBool32 captureTimeIsExposure;
    //! XR_STEREO_CAMERA_STILL_SOURCE_*_BIT_DXR. Occupies what was tail padding: the
    //! struct's size is unchanged; zero-initialise it.
    uint32_t sourceFlags;
} XrStereoCameraStillDXR;

//! XrStereoCameraStillDXR::sourceFlags: the pixels went through LOSSY compression (e.g. a
//! per-lens JPEG the plug-in decoded) before the runtime got them — a RAW still is then
//! raw in geometry (unrectified, lens distortion intact), not in pixel fidelity.
#define XR_STEREO_CAMERA_STILL_SOURCE_LOSSY_BIT_DXR 0x00000001u

//! The still @c requestId of @c stream is ready: acquire it.
typedef struct XrEventDataStereoCameraStillReadyDXR {
    XrStructureType type; //!< XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_READY_DXR
    const void* XR_MAY_ALIAS next;
    XrStereoCameraStreamDXR stream;
    uint64_t requestId;
} XrEventDataStereoCameraStillReadyDXR;

//! The still @c requestId of @c stream will not come; @c result says why.
typedef struct XrEventDataStereoCameraStillFailedDXR {
    XrStructureType type; //!< XR_TYPE_EVENT_DATA_STEREO_CAMERA_STILL_FAILED_DXR
    const void* XR_MAY_ALIAS next;
    XrStereoCameraStreamDXR stream;
    uint64_t requestId;
    XrResult result;
} XrEventDataStereoCameraStillFailedDXR;

/*
 * Spec v9: GPU-buffer frame delivery (spec §5.10). Android only for now: the buffers
 * are AHardwareBuffers, typed void* here like every other platform handle in these
 * headers (cast to AHardwareBuffer*).
 */

//! One bit per XrStereoCameraOutputDXR value: bit (1 << value).
typedef XrFlags64 XrStereoCameraOutputFlagsDXR;
static const XrStereoCameraOutputFlagsDXR XR_STEREO_CAMERA_OUTPUT_RECTIFIED_BIT_DXR = 0x00000002;
static const XrStereoCameraOutputFlagsDXR XR_STEREO_CAMERA_OUTPUT_RAW_BIT_DXR = 0x00000004;

/*!
 * Chain on XrStereoCameraPropertiesDXR::next. Zero-initialise it: a camera without
 * GPU-buffer delivery (no XR_STEREO_CAMERA_TRANSPORT_AHARDWAREBUFFER_BIT_DXR in
 * supportedTransports) and a runtime older than v9 leave every field 0.
 */
typedef struct XrStereoCameraHardwareBufferCapabilitiesDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_HARDWARE_BUFFER_CAPABILITIES_DXR
    void* XR_MAY_ALIAS next;
    //! The outputs a stream of this camera can receive as hardware buffers (v9 runtimes: RAW).
    XrStereoCameraOutputFlagsDXR supportedOutputs;
    //! Frames one stream may hold at once (acquired and not yet released), >= 1. A frame
    //! released with a release fence that has not signalled is no longer held (spec §5.10.3);
    //! past the stream's pending-release allowance (2) an acquire returns
    //! XR_STEREO_CAMERA_FRAME_NOT_READY_DXR and the wake handle is signalled when one signals.
    uint32_t maxHeldFrames;
} XrStereoCameraHardwareBufferCapabilitiesDXR;

//! Why a stream that asked for AHARDWAREBUFFER was started on SHARED_MEMORY instead.
typedef enum XrStereoCameraHardwareBufferFallbackDXR {
    //! Not a fallback: the stream gets hardware buffers (or it never asked for them).
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_NONE_DXR = 0,
    //! The runtime's GPU-buffer path is switched off (kill switch) or not built.
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_DISABLED_DXR = 1,
    //! The camera's source cannot deliver hardware buffers now (its plug-in, device or mode).
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_SOURCE_DXR = 2,
    //! The stream's output or format is not served as hardware buffers.
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_OUTPUT_DXR = 3,
    //! The camera's frame budget is taken by other hardware-buffer streams.
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_BUDGET_DXR = 4,
    //! Another client's streams use the camera's buffers (they are never shared across clients).
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_OTHER_CLIENT_DXR = 5,
    //! A started stream (or the runtime itself) needs CPU frames the source cannot give alongside.
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_CPU_CONSUMER_DXR = 6,
    XR_STEREO_CAMERA_HARDWARE_BUFFER_FALLBACK_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraHardwareBufferFallbackDXR;

/*!
 * Chain on XrStereoCameraStreamInfoDXR::next (xrGetStereoCameraStreamInfoDXR, after
 * start). XrStereoCameraStreamInfoDXR::transport is the transport the stream really
 * got; this says why a GPU request fell back and how many frames it may hold.
 */
typedef struct XrStereoCameraStreamHardwareBufferInfoDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STREAM_HARDWARE_BUFFER_INFO_DXR
    void* XR_MAY_ALIAS next;
    XrStereoCameraHardwareBufferFallbackDXR fallbackReason;
    //! Frames this stream may hold at once; 0 when it was not granted hardware buffers.
    uint32_t maxHeldFrames;
} XrStereoCameraStreamHardwareBufferInfoDXR;

//! Y'CbCr colour model of a hardware-buffer frame; UNKNOWN = use the graphics API's suggestion.
typedef enum XrStereoCameraYcbcrModelDXR {
    XR_STEREO_CAMERA_YCBCR_MODEL_UNKNOWN_DXR = 0,
    XR_STEREO_CAMERA_YCBCR_MODEL_BT601_DXR = 1,
    XR_STEREO_CAMERA_YCBCR_MODEL_BT709_DXR = 2,
    XR_STEREO_CAMERA_YCBCR_MODEL_BT2020_DXR = 3,
    XR_STEREO_CAMERA_YCBCR_MODEL_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraYcbcrModelDXR;

//! Y'CbCr range of a hardware-buffer frame; UNKNOWN = use the graphics API's suggestion.
typedef enum XrStereoCameraYcbcrRangeDXR {
    XR_STEREO_CAMERA_YCBCR_RANGE_UNKNOWN_DXR = 0,
    XR_STEREO_CAMERA_YCBCR_RANGE_FULL_DXR = 1,
    XR_STEREO_CAMERA_YCBCR_RANGE_NARROW_DXR = 2,
    XR_STEREO_CAMERA_YCBCR_RANGE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrStereoCameraYcbcrRangeDXR;

/*!
 * Chain on XrStereoCameraFrameDXR::next; REQUIRED on an AHARDWAREBUFFER stream
 * (xrAcquireStereoCameraFrameDXR is XR_ERROR_VALIDATION_FAILURE without it, and holds
 * nothing). Filled only when the acquire returns XR_SUCCESS; the frame is then HELD by
 * the stream until xrReleaseStereoCameraFrameDXR(frameIndex) (spec §5.10 lifetime).
 *
 * Eye e's picture is eyeRect[e] of buffer[e], turned clockwise by eyeRotation: the
 * result is pixel-for-pixel the eye a SHARED_MEMORY frame of the same stream would
 * carry (same orientation, same calibration). The buffers are read-only, GPU-sampled,
 * and in an implementation-defined layout: sample them through the graphics API's
 * external-format path (Vulkan VkExternalFormatANDROID + VkSamplerYcbcrConversion),
 * never assume an NV12 byte layout or CPU access.
 */
typedef struct XrStereoCameraFrameHardwareBuffersDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_FRAME_HARDWARE_BUFFERS_DXR
    void* XR_MAY_ALIAS next;
    //! AHardwareBuffer* per eye, BORROWED from the runtime's client library: valid while
    //! the stream exists and bufferSetId is current (and, past that, while a frame of the
    //! old set is still held). AHardwareBuffer_acquire to keep one longer.
    void* buffer[2];
    //! Identifies the stream's current buffer set; a new value = new buffers (re-import,
    //! re-query their external format). Never 0 on a filled struct.
    uint64_t bufferSetId;
    //! Each eye's buffer's index in the set (stable for the set's life): an import-cache key.
    uint32_t bufferIndex[2];
    //! Each eye's picture inside its buffer, buffer pixels, before the turn.
    XrRect2Di eyeRect[2];
    //! Clockwise turn (0, 90, 180, 270) applied to each cropped eye; both eyes alike.
    uint32_t eyeRotation;
    //! sync_file per eye that signals when the buffer's contents are complete, or -1 =
    //! complete now. The caller owns (closes) every fd != -1.
    int32_t acquireFenceFd[2];
    //! Y'CbCr encoding of the samples, as the source states it. Prefer these over the
    //! graphics API's suggested model / range; UNKNOWN = use the suggestion.
    XrStereoCameraYcbcrModelDXR ycbcrModel;
    XrStereoCameraYcbcrRangeDXR ycbcrRange;
} XrStereoCameraFrameHardwareBuffersDXR;

/*!
 * xrReleaseStereoCameraFrameDXR: give a held frame back. releaseFenceFd is a sync_file
 * that signals when the caller's GPU has finished READING both eyes' buffers, or -1 =
 * finished already. On XR_SUCCESS the fd belongs to the runtime; otherwise it stays the
 * caller's to close.
 */
typedef struct XrStereoCameraFrameReleaseInfoDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_FRAME_RELEASE_INFO_DXR
    const void* XR_MAY_ALIAS next;
    //! XrStereoCameraFrameDXR::frameIndex of a frame this stream holds.
    uint64_t frameIndex;
    int32_t releaseFenceFd;
} XrStereoCameraFrameReleaseInfoDXR;

/*
 * Spec v10: D3D11 texture frame delivery (Windows). The service copies each frame
 * it publishes to the stream into one of three shared textures on the client's
 * adapter, so the client samples (or copies into its encoder's input) on its own
 * GPU without a CPU copy of the frame. Handles are typed uint64_t, like every
 * other platform handle in this header (cast to HANDLE).
 */

/*!
 * Chain on XrStereoCameraStreamCreateInfoDXR::next with transport
 * XR_STEREO_CAMERA_TRANSPORT_D3D11_TEXTURE_DXR. Absent (or adapterLuid 0) = the
 * runtime's default adapter; the adapter used is reported back in
 * XrStereoCameraStreamD3D11TexturesDXR. A shared texture opens only on the
 * adapter it was created on, so pass the LUID of the device that will open it.
 */
typedef struct XrStereoCameraStreamD3D11InfoDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STREAM_D3D11_INFO_DXR
    const void* XR_MAY_ALIAS next;
    //! DXGI_ADAPTER_DESC::AdapterLuid as ((uint64_t)HighPart << 32) | LowPart; 0 = default.
    uint64_t adapterLuid;
} XrStereoCameraStreamD3D11InfoDXR;

/*!
 * Chain on XrStereoCameraStreamInfoDXR::next (after start). Filled when the stream's
 * transport is D3D11_TEXTURE: textureCount (3) shared textures, frame-sized
 * (XrStereoCameraStreamInfoDXR::extent), DXGI format @c dxgiFormat (NV12 = 103,
 * B8G8R8A8_UNORM = 87, R8_UNORM = 61 for GRAY8), no keyed mutex, bind flag
 * SHADER_RESOURCE; and two shared ID3D11Fences. Every handle is a NEW NT handle
 * the caller closes, created for this START: after a stop and a new start, call
 * xrGetStereoCameraStreamInfoDXR again. Open the textures with
 * ID3D11Device1::OpenSharedResource1 and the fences with
 * ID3D11Device5::OpenSharedFence, on the adapter @c adapterLuid.
 *
 * Per frame (XrStereoCameraFrameDXR::slot = the texture index, and
 * XrStereoCameraFrameD3D11TextureDXR::readyValue):
 *  - READY. GPU-wait @c readyFence for readyValue before reading the texture
 *    (ID3D11DeviceContext4::Wait). The runtime signals it after its copy.
 *  - RELEASE. After queueing the last GPU read of that frame, queue
 *    Signal(@c releaseFence, readyValue). Values only increase (frames are
 *    acquired in order). The runtime writes a texture again only once the
 *    release fence has reached the value of the frame acquired from it; it never
 *    waits for that, it skips the frame for this stream instead. A client that
 *    never signals stops receiving frames after the first two acquires.
 *  - Latest-wins and pinning are the ring's: a frame is the newest published,
 *    and its texture is not written while it is the stream's latest acquire.
 *
 * fallbackReason says why a D3D11_TEXTURE request was started on SHARED_MEMORY
 * (the XrStereoCameraHardwareBufferFallbackDXR values: DISABLED = the runtime's
 * kill switch or a non-Windows runtime, SOURCE = no device or textures on that
 * adapter, OUTPUT = the camera's frames cannot be delivered that way, e.g. an
 * app share); every handle is then 0.
 */
typedef struct XrStereoCameraStreamD3D11TexturesDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_STREAM_D3D11_TEXTURES_DXR
    void* XR_MAY_ALIAS next;
    XrStereoCameraHardwareBufferFallbackDXR fallbackReason;
    uint32_t dxgiFormat;
    uint64_t adapterLuid;
    uint32_t textureCount;
    uint64_t textures[XR_STEREO_CAMERA_RING_SLOTS_DXR];
    uint64_t readyFence;
    uint64_t releaseFence;
} XrStereoCameraStreamD3D11TexturesDXR;

/*!
 * Chain on XrStereoCameraFrameDXR::next on a D3D11_TEXTURE stream: the value of
 * the stream's ready fence at which texture XrStereoCameraFrameDXR::slot holds
 * this frame; also the value to signal the release fence to once read. 0 on a
 * stream that runs on shared memory. Zero-initialise it.
 */
typedef struct XrStereoCameraFrameD3D11TextureDXR {
    XrStructureType type; //!< XR_TYPE_STEREO_CAMERA_FRAME_D3D11_TEXTURE_DXR
    void* XR_MAY_ALIAS next;
    uint64_t readyValue;
} XrStereoCameraFrameD3D11TextureDXR;

typedef XrResult (XRAPI_PTR *PFN_xrEnumerateStereoCamerasDXR)(
    XrInstance instance, XrSystemId systemId, uint32_t capacityInput, uint32_t* countOutput,
    XrStereoCameraPropertiesDXR* cameras);
typedef XrResult (XRAPI_PTR *PFN_xrGetStereoCameraCalibrationDXR)(
    XrInstance instance, uint64_t cameraId, XrStereoCameraCalibrationDXR* calibration);
typedef XrResult (XRAPI_PTR *PFN_xrCreateStereoCameraStreamDXR)(
    XrInstance instance, const XrStereoCameraStreamCreateInfoDXR* createInfo, XrStereoCameraStreamDXR* stream);
typedef XrResult (XRAPI_PTR *PFN_xrDestroyStereoCameraStreamDXR)(XrStereoCameraStreamDXR stream);
typedef XrResult (XRAPI_PTR *PFN_xrStartStereoCameraStreamDXR)(XrStereoCameraStreamDXR stream);
typedef XrResult (XRAPI_PTR *PFN_xrStopStereoCameraStreamDXR)(XrStereoCameraStreamDXR stream);
typedef XrResult (XRAPI_PTR *PFN_xrGetStereoCameraStreamInfoDXR)(
    XrStereoCameraStreamDXR stream, XrStereoCameraStreamInfoDXR* info);
typedef XrResult (XRAPI_PTR *PFN_xrAcquireStereoCameraFrameDXR)(
    XrStereoCameraStreamDXR stream, XrStereoCameraFrameDXR* frame);
typedef XrResult (XRAPI_PTR *PFN_xrGetStereoCameraStreamStatsDXR)(
    XrStereoCameraStreamDXR stream, XrStereoCameraStreamStatsDXR* stats);
// Spec v8.
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateStereoCameraModesDXR)(
    XrInstance instance, uint64_t cameraId, uint32_t capacityInput, uint32_t* countOutput,
    XrStereoCameraModeDXR* modes);
typedef XrResult (XRAPI_PTR *PFN_xrSetStereoCameraControlsDXR)(
    XrStereoCameraStreamDXR stream, const XrStereoCameraControlsDXR* controls);
typedef XrResult (XRAPI_PTR *PFN_xrReleaseStereoCameraControlsDXR)(XrStereoCameraStreamDXR stream);
typedef XrResult (XRAPI_PTR *PFN_xrRequestStereoCameraStillDXR)(
    XrStereoCameraStreamDXR stream, const XrStereoCameraStillRequestDXR* request, uint64_t* requestId);
typedef XrResult (XRAPI_PTR *PFN_xrAcquireStereoCameraStillDXR)(
    XrStereoCameraStreamDXR stream, uint64_t requestId, XrStereoCameraStillDXR* still);
typedef XrResult (XRAPI_PTR *PFN_xrReleaseStereoCameraStillDXR)(XrStereoCameraStreamDXR stream, uint64_t requestId);
// Spec v9.
typedef XrResult (XRAPI_PTR *PFN_xrReleaseStereoCameraFrameDXR)(
    XrStereoCameraStreamDXR stream, const XrStereoCameraFrameReleaseInfoDXR* releaseInfo);

#ifndef XR_NO_PROTOTYPES
#ifdef XR_EXTENSION_PROTOTYPES

//! Two-call idiom. An in-process instance, a plug-in with no camera, and the
//! kill switch all report count 0 — indistinguishable on purpose. Each call
//! may re-query the camera sources (spec v4); listen for
//! XrEventDataStereoCamerasChangedDXR instead of polling.
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateStereoCamerasDXR(
    XrInstance instance, XrSystemId systemId, uint32_t capacityInput, uint32_t* countOutput,
    XrStereoCameraPropertiesDXR* cameras);

//! Calibration of the camera @p cameraId. Consent-gated (spec §7.1, §7.5).
XRAPI_ATTR XrResult XRAPI_CALL xrGetStereoCameraCalibrationDXR(
    XrInstance instance, uint64_t cameraId, XrStereoCameraCalibrationDXR* calibration);

XRAPI_ATTR XrResult XRAPI_CALL xrCreateStereoCameraStreamDXR(
    XrInstance instance, const XrStereoCameraStreamCreateInfoDXR* createInfo, XrStereoCameraStreamDXR* stream);

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyStereoCameraStreamDXR(XrStereoCameraStreamDXR stream);

//! The authorisation point, and where the service opens the source.
XRAPI_ATTR XrResult XRAPI_CALL xrStartStereoCameraStreamDXR(XrStereoCameraStreamDXR stream);

XRAPI_ATTR XrResult XRAPI_CALL xrStopStereoCameraStreamDXR(XrStereoCameraStreamDXR stream);

//! Valid after start. Chain XrStereoCameraStreamTransportDXR to receive the
//! ring section + wake handle (new handles each call; caller closes).
XRAPI_ATTR XrResult XRAPI_CALL xrGetStereoCameraStreamInfoDXR(
    XrStereoCameraStreamDXR stream, XrStereoCameraStreamInfoDXR* info);

//! Newest frame newer than the last one acquired, or XR_STEREO_CAMERA_FRAME_NOT_READY_DXR.
XRAPI_ATTR XrResult XRAPI_CALL xrAcquireStereoCameraFrameDXR(
    XrStereoCameraStreamDXR stream, XrStereoCameraFrameDXR* frame);

XRAPI_ATTR XrResult XRAPI_CALL xrGetStereoCameraStreamStatsDXR(
    XrStereoCameraStreamDXR stream, XrStereoCameraStreamStatsDXR* stats);

//! Spec v8: the camera's capture modes (two-call idiom). A camera whose source
//! lists none reports exactly one: its default mode.
XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateStereoCameraModesDXR(
    XrInstance instance, uint64_t cameraId, uint32_t capacityInput, uint32_t* countOutput,
    XrStereoCameraModeDXR* modes);

//! Spec v8: set focus / metering / exposure on a STARTED stream's camera. The first
//! stream to set controls holds them (XR_ERROR_STEREO_CAMERA_CONTROL_HELD_DXR for
//! the others) until it releases, stops or ends, or its frames are withheld
//! (background, lock, sharing off: it is told SUSPENDED and must set its controls
//! again once the camera is AVAILABLE to it). XR_ERROR_FEATURE_UNSUPPORTED on a
//! camera without (those) controls.
XRAPI_ATTR XrResult XRAPI_CALL xrSetStereoCameraControlsDXR(
    XrStereoCameraStreamDXR stream, const XrStereoCameraControlsDXR* controls);

//! Spec v8: give the controls back; the camera returns to its defaults.
XRAPI_ATTR XrResult XRAPI_CALL xrReleaseStereoCameraControlsDXR(XrStereoCameraStreamDXR stream);

//! Spec v8: ask for one still pair on a STARTED stream; completion is an event.
XRAPI_ATTR XrResult XRAPI_CALL xrRequestStereoCameraStillDXR(
    XrStereoCameraStreamDXR stream, const XrStereoCameraStillRequestDXR* request, uint64_t* requestId);

//! Spec v8: the ready still @p requestId (after its ready event).
XRAPI_ATTR XrResult XRAPI_CALL xrAcquireStereoCameraStillDXR(
    XrStereoCameraStreamDXR stream, uint64_t requestId, XrStereoCameraStillDXR* still);

//! Spec v8: forget still @p requestId (acquired or not); the runtime frees its copy.
XRAPI_ATTR XrResult XRAPI_CALL xrReleaseStereoCameraStillDXR(XrStereoCameraStreamDXR stream, uint64_t requestId);

//! Spec v9: give back a frame an AHARDWAREBUFFER stream holds (spec §5.10). A frame the
//! runtime already reclaimed (stop, end, frames withheld) is a no-op XR_SUCCESS; a
//! frameIndex this stream never held is XR_ERROR_VALIDATION_FAILURE; a SHARED_MEMORY
//! stream is XR_ERROR_FEATURE_UNSUPPORTED (its frames are pinned until the next acquire).
XRAPI_ATTR XrResult XRAPI_CALL xrReleaseStereoCameraFrameDXR(
    XrStereoCameraStreamDXR stream, const XrStereoCameraFrameReleaseInfoDXR* releaseInfo);

#endif /* XR_EXTENSION_PROTOTYPES */
#endif /* !XR_NO_PROTOTYPES */

#ifdef __cplusplus
}
#endif

#endif // XR_DXR_STEREO_CAMERA_H
