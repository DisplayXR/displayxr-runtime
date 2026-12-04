// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Report this process's OpenXR sessions to the runtime's session registry (P2b).
 *
 * C face of org.freedesktop.monado.ipc.SessionStatusReporter, loaded from the runtime APK
 * into whatever process runs the session (an in-process app, or an IPC client). Calls
 * never block the caller: JNI runs on one native worker thread, the Java side hands off
 * to a background thread, and the
 * binder interface is oneway.
 *
 * @ingroup aux_android
 */

#pragma once

#include <xrt/xrt_config_os.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef XRT_OS_ANDROID

#ifdef __cplusplus
extern "C" {
#endif

#define ANDROID_SESSION_STATUS_IN_PROCESS 0
#define ANDROID_SESSION_STATUS_IPC 1

/*!
 * Upsert a session's state in the registry. Callers send on change only.
 *
 * @param tracking -1 not known, 0 no viewer tracked, 1 viewer tracked.
 * @param visible the session is VISIBLE or FOCUSED.
 * @param focused the session is FOCUSED (the foreground app the user is giving input to).
 * @return false when the bridge could not be reached (it retries on later calls).
 */
bool
android_session_status_report(uint32_t session_key,
                              int deployment,
                              uint32_t mode_index,
                              bool display_3d,
                              int tracking,
                              bool visible,
                              bool focused);

/*!
 * The session ended or is being destroyed. Idempotent.
 */
void
android_session_status_end(uint32_t session_key);

#ifdef __cplusplus
}
#endif

#endif // XRT_OS_ANDROID
