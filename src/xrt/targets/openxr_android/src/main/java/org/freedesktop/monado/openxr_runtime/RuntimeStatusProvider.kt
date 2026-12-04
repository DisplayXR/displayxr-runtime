// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Read-only runtime status for the Android DXR Dashboard (P2).
 * @author David Fattal
 */
package org.freedesktop.monado.openxr_runtime

import android.Manifest
import android.app.ActivityManager
import android.app.NotificationManager
import android.content.ComponentName
import android.content.ContentProvider
import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Message
import android.os.Messenger
import android.os.PowerManager
import android.provider.Settings
import android.util.Log
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import org.freedesktop.monado.ipc.MonadoService
import org.freedesktop.monado.ipc.SessionRegistry
import org.freedesktop.monado.ipc.SlotBroker
import org.json.JSONArray
import org.json.JSONObject

/**
 * `content://com.displayxr.runtime.status`: what the Android DXR Dashboard
 * (com.displayxr.installer) reads to build its Home and Troubleshooting pages.
 * Contract: docs/specs/runtime/android-runtime-status-provider.md.
 *
 * Read-only and `call()`-only. Two methods:
 *  - `status`: cheap, in-process facts (versions, Android permissions, the
 *    satellite slot owners). It never loads the display plug-in, never opens a
 *    camera and never binds or starts the runtime service, so it is safe to call
 *    while a 3D app runs.
 *  - `selftest`: the dashboard's "Check my setup". Runs the existing `:diag`
 *    query (the `displayxr-cli info` + `selftest` core, real plug-in discovery)
 *    and returns its `info` and `selftest` objects unchanged.
 *
 * Only the DXR Dashboard may call it: [callerAllowed].
 */
class RuntimeStatusProvider : ContentProvider() {

    companion object {
        const val AUTHORITY = "com.displayxr.runtime.status"
        const val SCHEMA = 1
        const val METHOD_STATUS = "status"
        const val METHOD_SELFTEST = "selftest"
        const val KEY_JSON = "json"
        const val KEY_SCHEMA = "schema"

        /** The DXR Dashboard (Android DXR Installer) package. */
        const val DASHBOARD_PACKAGE = "com.displayxr.installer"

        /**
         * SHA-256 of the one certificate that signs every published
         * DisplayXR-Installer APK: displayxr-installer
         * android-installer/release-signing-cert.sha256. Public, not a secret.
         * Changes only with a key rotation there.
         */
        private const val DASHBOARD_RELEASE_CERT_SHA256 =
            "7df5e3233c76abf9544311268e76d57e1240c83805a5fd33ac91a4ab5371f8ce"

        private const val SELFTEST_TIMEOUT_MS = 15_000L
        private const val TAG = "DXR-status"

        /** Result of the last `selftest` in this runtime process; the dashboard keeps nothing. */
        @Volatile private var lastSelftest: JSONObject? = null

        private fun hexToBytes(hex: String): ByteArray =
            ByteArray(hex.length / 2) { i -> hex.substring(2 * i, 2 * i + 2).toInt(16).toByte() }
    }

    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle {
        val ctx = context ?: throw IllegalStateException("no context")
        val caller = callingPackage
        if (!callerAllowed(ctx, caller)) {
            Log.w(TAG, "refused $method from ${caller ?: "?"}")
            throw SecurityException("$AUTHORITY is readable by the DXR Dashboard only")
        }
        val json =
            when (method) {
                METHOD_STATUS -> status(ctx)
                METHOD_SELFTEST -> selftest(ctx)
                else -> throw IllegalArgumentException("unknown method '$method'")
            }
        return Bundle().apply {
            putString(KEY_JSON, json.toString())
            putInt(KEY_SCHEMA, SCHEMA)
        }
    }

    /**
     * The runtime itself, or com.displayxr.installer signed with its release
     * key. A runtime that is itself a debug build also accepts any signer of
     * that package: installer debug builds are signed with each CI runner's
     * throwaway key, so there is no stable debug certificate to pin. A
     * released runtime never trusts a debug-signed dashboard.
     *
     * A signature permission cannot express this: the two APKs have different
     * keys. minSdk is 29, so hasSigningCertificate (API 28) always exists.
     */
    private fun callerAllowed(ctx: Context, caller: String?): Boolean {
        if (caller == ctx.packageName) return true
        // Debug runtime only: adb (`adb shell content call --uri content://com.displayxr.runtime.status
        // --method status`) for dev smoke tests. Shell is uid 2000, a rooted adbd uid 0.
        if (BuildConfig.DEBUG && Binder.getCallingUid().let { it == android.os.Process.SHELL_UID || it == android.os.Process.ROOT_UID }) {
            return true
        }
        if (caller == null) return false
        if (caller != DASHBOARD_PACKAGE) return false
        val pm = ctx.packageManager
        if (pm.hasSigningCertificate(caller, hexToBytes(DASHBOARD_RELEASE_CERT_SHA256), PackageManager.CERT_INPUT_SHA256)) {
            return true
        }
        if (BuildConfig.DEBUG) {
            Log.w(TAG, "debug runtime: accepting $caller without the release certificate")
            return true
        }
        return false
    }

    // --- status ---------------------------------------------------------------------------------

    private fun status(ctx: Context): JSONObject {
        val root = JSONObject()
        root.put("schema", SCHEMA)
        root.put("generated_ms", System.currentTimeMillis())

        val pkgInfo = ctx.packageManager.getPackageInfo(ctx.packageName, PackageManager.GET_META_DATA)
        root.put(
            "runtime",
            JSONObject().apply {
                put("version", pkgInfo.versionName ?: JSONObject.NULL)
                put("version_code", pkgInfo.longVersionCode)
            },
        )

        // Stamped into the manifest at build time from the CNSDK drop (build.gradle).
        // "none" = built CNSDK-free. min_services: display services older than the
        // loader the runtime was built against are reported as out of date.
        val meta = pkgInfo.applicationInfo?.metaData
        val loaderVersion = meta?.getString("com.displayxr.CNSDK_LOADER_VERSION")?.takeIf { it != "none" }
        val loaderBuild = meta?.getString("com.displayxr.CNSDK_LOADER_BUILD")?.takeIf { it != "none" && it != "unknown" }
        root.put(
            "cnsdk_loader",
            if (loaderVersion == null) JSONObject.NULL
            else
                JSONObject().apply {
                    put("version", loaderVersion)
                    put("build", loaderBuild ?: JSONObject.NULL)
                    put("min_services", loaderVersion)
                },
        )

        val pm = ctx.getSystemService(Context.POWER_SERVICE) as PowerManager
        val nm = ctx.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        root.put(
            "android",
            JSONObject().apply {
                put("service_running", isServiceRunning(ctx))
                put("battery_unrestricted", pm.isIgnoringBatteryOptimizations(ctx.packageName))
                put("overlay_allowed", Settings.canDrawOverlays(ctx))
                put(
                    "camera_granted",
                    ctx.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED,
                )
                put("notifications_allowed", nm.areNotificationsEnabled())
            },
        )

        // Apps on a satellite compositor right now (ADR-036). Partial by nature: an app
        // running the runtime in-process (the hybrid default) never appears here.
        val sats = JSONArray()
        SlotBroker.current?.owners()?.forEach { (slot, pkg) ->
            sats.put(JSONObject().apply {
                put("slot", slot)
                put("package", pkg)
            })
        }
        root.put("satellites", sats)

        // P2b: every running OpenXR session, wherever it runs (in-process, satellite or main
        // service), as it last reported itself. The registry service exists only while some
        // process reports, so "not up" and "no sessions" are both [].
        root.put(
            "sessions",
                JSONArray().apply {
                    val nowElapsed = android.os.SystemClock.elapsedRealtime()
                    for (e in SessionRegistry.current?.snapshot().orEmpty()) {
                        put(JSONObject().apply {
                            put("package", e.pkg)
                            put("pid", e.pid)
                            put("deployment", if (e.deployment == 0) "in_process" else "ipc")
                            put("mode_index", e.modeIndex)
                            put("display_3d", e.display3d)
                            put("tracking", when (e.tracking) { 1 -> true; 0 -> false; else -> JSONObject.NULL })
                            put("visible", e.visible)
                            put("focused", e.focused)
                            put("age_ms", nowElapsed - e.updatedMs)
                        })
                    }
                },
        )

        root.put(
            "last_selftest",
            lastSelftest?.let { st ->
                JSONObject().apply {
                    put("at_ms", st.optLong("generated_ms"))
                    put("verdict", st.optJSONObject("selftest")?.optString("verdict") ?: JSONObject.NULL)
                }
            } ?: JSONObject.NULL,
        )
        return root
    }

    /**
     * Whether the main-process MonadoService exists. getRunningServices still
     * reports the caller's own services on every API level we ship.
     */
    @Suppress("DEPRECATION")
    private fun isServiceRunning(ctx: Context): Boolean {
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        val name = MonadoService::class.java.name
        return am.getRunningServices(Int.MAX_VALUE).any {
            it.service.packageName == ctx.packageName && it.service.className == name
        }
    }

    // --- selftest -------------------------------------------------------------------------------

    /**
     * Same path as DashboardActivity: bind DiagQueryService (its own `:diag`
     * process, which kills itself after replying) and wait for its JSON. Runs on
     * the binder thread the caller's call() arrived on, so it may block; the
     * reply is delivered on a private HandlerThread.
     */
    private fun selftest(ctx: Context): JSONObject {
        val result = AtomicReference<String?>(null)
        val done = CountDownLatch(1)
        val replyThread = HandlerThread("dxr-status-reply").apply { start() }
        val reply =
            Messenger(
                object : Handler(replyThread.looper) {
                    override fun handleMessage(msg: Message) {
                        if (msg.what == DiagQueryService.MSG_RESULT) {
                            result.set(msg.data.getString(DiagQueryService.KEY_JSON))
                            done.countDown()
                        }
                    }
                }
            )
        val conn =
            object : ServiceConnection {
                override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
                    try {
                        val msg = Message.obtain(null, DiagQueryService.MSG_RUN_QUERY)
                        msg.replyTo = reply
                        Messenger(binder).send(msg)
                    } catch (e: Exception) {
                        Log.e(TAG, "selftest: could not reach :diag", e)
                        done.countDown()
                    }
                }

                // Expected: :diag kills itself after replying.
                override fun onServiceDisconnected(name: ComponentName?) {}
            }

        val out = JSONObject()
        out.put("schema", SCHEMA)
        try {
            val bound = ctx.bindService(Intent(ctx, DiagQueryService::class.java), conn, Context.BIND_AUTO_CREATE)
            if (!bound || !done.await(SELFTEST_TIMEOUT_MS, TimeUnit.MILLISECONDS) || result.get() == null) {
                out.put("generated_ms", System.currentTimeMillis())
                out.put("error", if (bound) "timeout" else "diag service unavailable")
                return out
            }
        } finally {
            try {
                ctx.unbindService(conn)
            } catch (_: IllegalArgumentException) {
                // never bound
            }
            replyThread.quitSafely()
        }

        val root = try { JSONObject(result.get()!!) } catch (e: Exception) { JSONObject() }
        out.put("generated_ms", System.currentTimeMillis())
        out.put("info", root.optJSONObject("info") ?: JSONObject.NULL)
        out.put("selftest", root.optJSONObject("selftest") ?: JSONObject.NULL)
        lastSelftest = out
        return out
    }

    // --- not a table ----------------------------------------------------------------------------

    override fun query(uri: Uri, p: Array<out String>?, s: String?, a: Array<out String>?, o: String?): Cursor? = null

    override fun getType(uri: Uri): String? = null

    override fun insert(uri: Uri, values: ContentValues?): Uri? = throw UnsupportedOperationException("read-only")

    override fun delete(uri: Uri, s: String?, a: Array<out String>?): Int = throw UnsupportedOperationException("read-only")

    override fun update(uri: Uri, v: ContentValues?, s: String?, a: Array<out String>?): Int =
        throw UnsupportedOperationException("read-only")
}
