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
 * The registry's bookkeeping, free of Android so it can be unit-tested.
 *
 * The service is exported (every app binds it), so the table is BOUNDED: at most
 * [perUidCap] sessions per calling uid and [globalCap] in total. A report beyond either cap
 * evicts the oldest entry (by update time) of that uid, or globally. A misbehaving app can
 * churn its own entries but cannot grow the runtime's main process or bloat the status JSON.
 *
 * @param T the per-process token type (an IBinder in production).
 */
class SessionTable<T : Any>(val perUidCap: Int = PER_UID_CAP, val globalCap: Int = GLOBAL_CAP) {

    data class Entry<T>(
        val token: T,
        val uid: Int,
        val pkg: String,
        /** Reported by the caller (a oneway call carries no calling pid): display only. */
        val pid: Int,
        val sessionKey: Int,
        val deployment: Int,
        val modeIndex: Int,
        val display3d: Boolean,
        val tracking: Int,
        val visible: Boolean,
        /** XR_SESSION_STATE_FOCUSED: the session the user is looking at and giving input to. */
        val focused: Boolean,
        /** Monotonic ms of the last report. */
        val updatedMs: Long,
    )

    private val entries = LinkedHashMap<Pair<T, Int>, Entry<T>>()

    /**
     * Upsert [e]. Returns the tokens that no longer own any entry because of evictions, so the
     * caller can drop its death links for them.
     */
    fun put(e: Entry<T>): Set<T> {
        val key = e.token to e.sessionKey
        entries[key] = e
        val evicted = ArrayList<Entry<T>>()
        while (entries.values.count { it.uid == e.uid } > perUidCap) {
            val oldest = entries.values.filter { it.uid == e.uid && (it.token to it.sessionKey) != key }
                .minByOrNull { it.updatedMs } ?: break
            entries.remove(oldest.token to oldest.sessionKey)
            evicted += oldest
        }
        while (entries.size > globalCap) {
            val oldest = entries.values.filter { (it.token to it.sessionKey) != key }
                .minByOrNull { it.updatedMs } ?: break
            entries.remove(oldest.token to oldest.sessionKey)
            evicted += oldest
        }
        return orphaned(evicted.map { it.token })
    }

    /** Remove one session. Returns the token if it now owns nothing. */
    fun remove(token: T, sessionKey: Int): Set<T> {
        entries.remove(token to sessionKey) ?: return emptySet()
        return orphaned(listOf(token))
    }

    /** Remove every session of [token] (its process died). Returns how many went. */
    fun removeToken(token: T): Int {
        val before = entries.size
        entries.keys.removeAll { it.first == token }
        return before - entries.size
    }

    fun snapshot(): List<Entry<T>> = entries.values.sortedBy { it.updatedMs }

    val size: Int
        get() = entries.size

    private fun orphaned(tokens: List<T>): Set<T> =
        tokens.toSet().filterTo(HashSet()) { t -> entries.keys.none { it.first == t } }

    companion object {
        /** More than any app needs: one OpenXR session per process, a few processes per app. */
        const val PER_UID_CAP = 8
        const val GLOBAL_CAP = 64
    }
}

/**
 * Holds what every running OpenXR session last reported (ISessionRegistry). Read by the
 * runtime's status provider through [current] in the same (main) process.
 *
 * Nothing here is trusted beyond "the calling uid says so": the package is resolved from
 * the calling uid, so an app can describe only its own sessions, and only up to
 * [SessionTable.PER_UID_CAP] of them.
 */
class SessionRegistry(private val context: Context) : ISessionRegistry.Stub() {

    private val lock = Any()
    private val table = SessionTable<IBinder>()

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
        focused: Boolean,
    ) {
        if (processToken == null) return
        val uid = Binder.getCallingUid()
        val pkg = resolveCallerPackage(uid, claimedPackage)
        synchronized(lock) {
            if (!linked.containsKey(processToken)) {
                val dr = IBinder.DeathRecipient { dropProcess(processToken) }
                try {
                    processToken.linkToDeath(dr, 0)
                } catch (e: Exception) {
                    return // already dead: nothing to record
                }
                linked[processToken] = dr
            }
            val orphans =
                table.put(
                    SessionTable.Entry(
                        processToken,
                        uid,
                        pkg,
                        pid,
                        sessionKey,
                        deployment,
                        modeIndex,
                        display3d,
                        tracking.coerceIn(-1, 1),
                        visible,
                        focused,
                        SystemClock.elapsedRealtime(),
                    )
                )
            orphans.forEach { unlinkLocked(it) }
        }
    }

    override fun end(processToken: IBinder?, sessionKey: Int) {
        if (processToken == null) return
        synchronized(lock) { table.remove(processToken, sessionKey).forEach { unlinkLocked(it) } }
    }

    /** Snapshot for the status provider, oldest session first. */
    fun snapshot(): List<SessionTable.Entry<IBinder>> = synchronized(lock) { table.snapshot() }

    private fun dropProcess(token: IBinder) {
        synchronized(lock) {
            val n = table.removeToken(token)
            linked.remove(token)
            Log.i(TAG, "reporter process died: dropped $n session(s)")
        }
    }

    private fun unlinkLocked(token: IBinder) {
        val dr = linked.remove(token) ?: return
        try {
            token.unlinkToDeath(dr, 0)
        } catch (_: Exception) {}
    }

    private fun resolveCallerPackage(uid: Int, claimed: String?): String {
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
