// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-session status registry and its service (Android DXR Dashboard, P2b).
 * @author David Fattal
 */
package org.freedesktop.monado.ipc

import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.Binder
import android.os.IBinder
import android.os.SystemClock
import android.util.Log

/**
 * Holds what every running OpenXR session last reported (ISessionRegistry). Read by the
 * runtime's status provider through [current] in the same (main) process.
 *
 * Nothing here is trusted beyond "the calling uid says so": the package is resolved from
 * the calling uid, so an app can only describe its own sessions.
 */
class SessionRegistry(private val context: Context) : ISessionRegistry.Stub() {

    data class Entry(
        val pkg: String,
        val pid: Int,
        val sessionKey: Int,
        val deployment: Int,
        val modeIndex: Int,
        val display3d: Boolean,
        val tracking: Int,
        val visible: Boolean,
        /** SystemClock.elapsedRealtime() of the last report. */
        val updatedElapsedMs: Long,
    )

    private val lock = Any()

    /** Keyed by (process token, session key). */
    private val entries = HashMap<Pair<IBinder, Int>, Entry>()

    /** Process tokens we are linked to, so each gets one death recipient. */
    private val linked = HashMap<IBinder, IBinder.DeathRecipient>()

    override fun report(
        processToken: IBinder?,
        claimedPackage: String?,
        pid: Int,
        sessionKey: Int,
        deployment: Int,
        modeIndex: Int,
        display3d: Boolean,
        tracking: Int,
        visible: Boolean,
    ) {
        if (processToken == null) return
        val pkg = resolveCallerPackage(claimedPackage)
        synchronized(lock) {
            if (!linked.containsKey(processToken)) {
                val dr = IBinder.DeathRecipient { dropProcess(processToken) }
                try {
                    processToken.linkToDeath(dr, 0)
                } catch (e: Exception) {
                    // Already dead: nothing to record.
                    return
                }
                linked[processToken] = dr
            }
            entries[processToken to sessionKey] =
                Entry(
                    pkg,
                    pid,
                    sessionKey,
                    deployment,
                    modeIndex,
                    display3d,
                    tracking.coerceIn(-1, 1),
                    visible,
                    SystemClock.elapsedRealtime(),
                )
        }
    }

    override fun end(processToken: IBinder?, sessionKey: Int) {
        if (processToken == null) return
        synchronized(lock) {
            entries.remove(processToken to sessionKey)
            if (entries.keys.none { it.first == processToken }) unlinkLocked(processToken)
        }
    }

    /** Snapshot for the status provider, oldest session first. */
    fun snapshot(): List<Entry> = synchronized(lock) { entries.values.sortedBy { it.updatedElapsedMs } }

    private fun dropProcess(token: IBinder) {
        synchronized(lock) {
            val before = entries.size
            entries.keys.removeAll { it.first == token }
            linked.remove(token)
            Log.i(TAG, "reporter process died: dropped ${before - entries.size} session(s)")
        }
    }

    private fun unlinkLocked(token: IBinder) {
        val dr = linked.remove(token) ?: return
        try {
            token.unlinkToDeath(dr, 0)
        } catch (_: Exception) {}
    }

    private fun resolveCallerPackage(claimed: String?): String {
        val uid = Binder.getCallingUid()
        val owned = context.packageManager.getPackagesForUid(uid)
        if (owned != null && owned.isNotEmpty()) {
            return if (claimed != null && owned.contains(claimed)) claimed else owned[0]
        }
        return "uid:$uid"
    }

    companion object {
        private const val TAG = "dxr-session-registry"

        /**
         * The registry of this (main) process while SessionRegistryService is up, else null.
         * Read by the runtime status provider; never written elsewhere.
         */
        @Volatile
        @JvmStatic
        var current: SessionRegistry? = null
            internal set
    }
}

/**
 * Hosts [SessionRegistry] in the runtime's main process. Started by the first reporting
 * session's bind (BIND_AUTO_CREATE | BIND_WAIVE_PRIORITY: the bind never raises anyone's
 * importance). Loads no native code and starts no runtime server.
 */
class SessionRegistryService : Service() {

    private lateinit var registry: SessionRegistry

    override fun onCreate() {
        super.onCreate()
        registry = SessionRegistry(this)
        SessionRegistry.current = registry
        Log.i(TAG, "onCreate: session registry up, pid=${android.os.Process.myPid()}")
    }

    override fun onBind(intent: Intent?): IBinder = registry

    override fun onDestroy() {
        if (SessionRegistry.current === registry) SessionRegistry.current = null
        super.onDestroy()
    }

    companion object {
        private const val TAG = "dxr-session-registry"

        /** Explicit component the reporter binds; kept next to the class it names. */
        const val CLASS_NAME = "org.freedesktop.monado.ipc.SessionRegistryService"
    }
}
