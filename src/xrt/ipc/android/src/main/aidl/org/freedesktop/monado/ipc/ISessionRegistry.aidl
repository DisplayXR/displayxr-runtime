// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-session status registry (Android DXR Dashboard, P2b).
 * @author David Fattal
 */

package org.freedesktop.monado.ipc;

/**
 * Every OpenXR session, in whatever process runs it (in-process app, IPC client of a
 * satellite or of the main service), reports its own state here, so the runtime's status
 * provider can tell the DXR Dashboard whether 3D is on and whether a viewer is tracked.
 *
 * ONEWAY on purpose: a reporting session never waits on the runtime's main process, so a
 * frozen or busy main process can never stall a 3D app. A lost report only leaves the
 * dashboard briefly stale.
 *
 * Lives in the runtime's MAIN process (SessionRegistryService) and loads no native code.
 */
oneway interface ISessionRegistry {
    /**
     * Upsert one session's state. Sent on change only, at most about once a second.
     *
     * @param processToken one Binder per reporting process; the registry links to its death
     *        and drops every session of that process when it dies.
     * @param claimedPackage advisory; the registry resolves the package from the calling uid.
     * @param pid the reporting process's pid (oneway calls carry no calling pid).
     * @param sessionKey unique per session within the reporting process.
     * @param deployment 0 = in-process, 1 = IPC (satellite or main service).
     * @param modeIndex the session's current rendering mode index (0 = 2D).
     * @param display3d whether the panel is in its 3D state for this session.
     * @param tracking -1 = not known (app did not enable XR_DXR_display_info, or no sample
     *        yet), 0 = no viewer tracked, 1 = viewer tracked.
     * @param visible whether the session is VISIBLE or FOCUSED.
     * @param focused whether the session is FOCUSED: the app the user is looking at and
     *        giving input to. Added after `visible`; a caller built before it sends nothing
     *        and the registry reads false.
     */
    void report(IBinder processToken, String claimedPackage, int pid, int sessionKey, int deployment,
                int modeIndex, boolean display3d, int tracking, boolean visible, boolean focused);

    /** The session ended or was destroyed. Idempotent. */
    void end(IBinder processToken, int sessionKey);
}
