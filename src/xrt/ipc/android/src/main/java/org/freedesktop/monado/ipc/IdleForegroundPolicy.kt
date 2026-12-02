// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Whether the resident main-process service stays a foreground service.
 * @ingroup ipc_android
 */
package org.freedesktop.monado.ipc

/**
 * Whether the resident main-process [MonadoService] keeps the foreground-service state after it
 * started, or leaves it at once (detaching its notification) and stays an ordinary started service.
 * Pure: no Android type, so it is unit-tested on the host.
 *
 * **Why.** The runtime opens the 3D camera from its own uid and holds the camera "only while in
 * use": the camera app-op is allowed only while the uid's state, as the app-op service has
 * COMMITTED it, carries the camera capability. That comes from the app that binds a satellite
 * (`BIND_INCLUDE_CAPABILITIES`), which puts the uid in the app-op state "foreground" (process state
 * bound-top). Up to Android 13 the app-op service ranks that state BELOW "foreground service", and
 * commits a move to a lower-ranked state only after a settle time (5 s by default,
 * `fg_service_state_settle_time`); a move up, or out of a background state into a foreground one,
 * is committed at once. So an idle uid parked at "foreground service" by this resident service
 * holds every camera open refused for about five seconds after a client app comes forward. A
 * started service that is not in the foreground puts the uid in "background" instead, and the bind
 * is committed at once. Android 14 no longer delays that move, so nothing changes there.
 *
 * **What it costs** (#1245). The foreground service is what kept the idle main process out of the
 * cached range. Without it the process stays a started service (a background state for the app-op
 * service, START_STICKY for the platform), but its importance decays to the cached range (at once
 * if the process has shown UI, after 30 minutes otherwise), where the platform may freeze it or
 * kill it under memory pressure. Stock Android thaws it on a bind and re-creates it after a kill. A
 * ROM whose background policy refuses to bind or create a service for another package once the
 * runtime is cached is where it can matter: there a client may again find no runtime after a long
 * idle, until the runtime is opened once. `debug.dxr.service_idle_detach=0` restores the
 * always-foreground behaviour.
 */
object IdleForegroundPolicy {
    /**
     * Android debug property. Unset or anything but `0`: the default below. `0`: always a
     * foreground service.
     */
    const val PROPERTY = "debug.dxr.service_idle_detach"

    /** First API level with "only while in use" camera access (Android 10). */
    const val FIRST_API = 29

    /**
     * Last API level whose app-op service delays the move from "foreground service" to
     * "foreground".
     */
    const val LAST_API = 33

    enum class Mode {
        /** A foreground service for as long as the service is started (the behaviour before). */
        ALWAYS_FOREGROUND,

        /** Enter the foreground state to answer the start, then leave it at once, still started. */
        DETACH_AFTER_START,
    }

    data class Decision(val mode: Mode, val reason: String)

    @JvmStatic
    fun decide(sdkInt: Int, isSatellite: Boolean, property: String?): Decision {
        if (isSatellite) {
            // A satellite lives exactly as long as its one client's binding.
            return Decision(Mode.ALWAYS_FOREGROUND, "satellite")
        }
        if (sdkInt > LAST_API) {
            return Decision(
                Mode.ALWAYS_FOREGROUND,
                "Android 14+ commits a client's bind to the uid state at once",
            )
        }
        if (sdkInt < FIRST_API) {
            return Decision(
                Mode.ALWAYS_FOREGROUND,
                "no while-in-use camera access before Android 10",
            )
        }
        val p = property?.trim() ?: ""
        if (p == "0" || p.equals("false", ignoreCase = true)) {
            return Decision(Mode.ALWAYS_FOREGROUND, "$PROPERTY=0")
        }
        return Decision(Mode.DETACH_AFTER_START, "default up to Android 13")
    }
}
