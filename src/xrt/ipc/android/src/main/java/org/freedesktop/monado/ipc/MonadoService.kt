// Copyright 2020, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Service implementation for exposing IMonado.
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @ingroup ipc_android
 */
package org.freedesktop.monado.ipc

import android.app.Notification
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Process
import android.util.Log
import dagger.hilt.android.AndroidEntryPoint
import javax.inject.Inject
import org.freedesktop.monado.auxiliary.IServiceNotification

/**
 * Implementation of a Service that provides the Monado AIDL interface.
 *
 * This is needed so that the APK can expose the binder service implemented in MonadoImpl.
 */
@AndroidEntryPoint
open class MonadoService : Service(), Watchdog.ShutdownListener {
    private lateinit var binder: MonadoImpl

    private lateinit var watchdog: Watchdog

    @Inject lateinit var serviceNotification: IServiceNotification

    /**
     * Which satellite compositor slot this service instance is, or `-1` for the classic single
     * main-process service (ADR-036 D3, #1031).
     *
     * The generated `MonadoServiceSlotN` subclasses, each declared with its own
     * `android:process=":dxrN"`, override this. Everything below that branches on it is about one
     * fact: a satellite hosts **exactly one** client, and must die with it.
     */
    protected open val slotIndex: Int
        get() = -1

    private val isSatellite: Boolean
        get() = slotIndex >= 0

    /**
     * Foreground-notification id, offset per slot: two `startForeground()` calls with the same id
     * would have the second process silently replace the first process's notification, and the
     * user would lose the shutdown affordance for one of the satellites.
     */
    private val notificationId: Int
        get() = serviceNotification.getNotificationId() + (if (slotIndex < 0) 0 else slotIndex + 1)

    /** Off-main-thread timer for the satellite exit backstop; see [scheduleSatelliteExit]. */
    private var exitThread: HandlerThread? = null

    /**
     * Main-process service only: whether it keeps the foreground-service state after a start
     * ([IdleForegroundPolicy]). Decided once in [onCreate]; null for a satellite.
     */
    private var idleMode: IdleForegroundPolicy.Mode? = null

    /** This service currently holds the foreground-service state. Main thread only. */
    private var inForeground = false

    /**
     * The main service has left the foreground-service state at least once since it was created
     * ([leaveForeground]). Every start (the original one and onCreate's own) answers with
     * startForeground() and leaves again; only the first is logged. Main thread only.
     */
    private var detachLogged = false

    override fun onCreate() {
        super.onCreate()
        Log.i(TAG, "onCreate: slot=$slotIndex pid=${Process.myPid()}")

        binder = MonadoImpl(this)
        watchdog =
            Watchdog(
                // If the surface comes from client, just stop the service when client disconnected
                // because the surface belongs to the client.
                //
                // In a satellite the client count is 0 or 1 by construction, so the shared
                // counting the watchdog was written for is trivially correct here — and onUnbind
                // below does not wait for it, it tears the process down directly.
                if (binder.canDrawOverOtherApps()) BuildConfig.WATCHDOG_TIMEOUT_MILLISECONDS else 0,
                this,
            )
        watchdog.startMonitor()

        if (!isSatellite) {
            val d =
                IdleForegroundPolicy.decide(
                    Build.VERSION.SDK_INT,
                    false,
                    systemProperty(IdleForegroundPolicy.PROPERTY, ""),
                )
            idleMode = d.mode
            // One line per main-service start: which rule is in force on this OS, and why. The
            // kill-switch hint only where the switch would change something.
            Log.w(
                TAG,
                "main service: Android API ${Build.VERSION.SDK_INT}, " +
                    (if (d.mode == IdleForegroundPolicy.Mode.DETACH_AFTER_START)
                        "leaves the foreground-service state after each start (stays started, " +
                            "notification kept) so a client's bind gives the camera at once " +
                            "(${d.reason}; ${IdleForegroundPolicy.PROPERTY}=0 keeps the " +
                            "foreground service)"
                    else "stays a foreground service (${d.reason})"),
            )
        }

        // start the service so it could be foregrounded
        val intent = Intent(this, javaClass)
        intent.action = BuildConfig.SERVICE_ACTION
        startService(intent)
    }

    override fun onDestroy() {
        super.onDestroy()
        Log.d(TAG, "onDestroy")

        binder.shutdown()
        watchdog.stopMonitor()
        if (isSatellite) {
            // Clean teardown finished ahead of the backstop timer — go now.
            Log.i(TAG, "onDestroy: satellite slot $slotIndex exiting (pid ${Process.myPid()})")
            Process.killProcess(Process.myPid())
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        Log.d(TAG, "onStartCommand")
        // if this isn't a restart
        if (intent != null) {
            when (intent.action) {
                BuildConfig.SERVICE_ACTION -> handleStart()
                BuildConfig.SHUTDOWN_ACTION -> handleShutdown(answerForegroundStart = true)
            }
        }
        return START_STICKY
    }

    override fun onBind(intent: Intent): IBinder? {
        Log.d(TAG, "onBind")
        watchdog.onClientConnected()
        return binder
    }

    private fun buildServiceNotification(): Notification {
        var flags = 0
        // From targeting S+, the PendingIntent needs one of FLAG_IMMUTABLE and FLAG_MUTABLE
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            flags = PendingIntent.FLAG_IMMUTABLE
        }
        // Explicit component and a per-slot request code: several services in this package
        // answer the shutdown action once the satellite slots exist, and an implicit
        // PendingIntent would always resolve to the main-process MonadoService — so the
        // notification for :dxr2 would shut down the wrong process. Distinct request codes
        // additionally keep the PendingIntents from aliasing onto one another.
        val pendingShutdownIntent =
            PendingIntent.getForegroundService(
                this,
                slotIndex + 1,
                Intent(this, javaClass).setAction(BuildConfig.SHUTDOWN_ACTION),
                flags,
            )

        return serviceNotification.buildNotification(this, pendingShutdownIntent)
    }

    private fun enterForeground() {
        val notification = buildServiceNotification()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(
                notificationId,
                notification,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MANIFEST,
            )
        } else {
            startForeground(notificationId, notification)
        }
        inForeground = true
    }

    private fun handleStart() {
        if (idleMode != IdleForegroundPolicy.Mode.DETACH_AFTER_START) {
            // Satellites, Android 14+, and the kill switch: exactly as before.
            enterForeground()
            return
        }
        // Up to Android 13 (IdleForegroundPolicy): answer the start with startForeground() (a
        // start through startForegroundService(), as the boot receiver's, requires it), then
        // leave the foreground state at once. The service stays started (START_STICKY, resident
        // for #1245) and its notification stays up with the shutdown action; what goes is the
        // uid's "foreground service" state, which up to Android 13 holds a client's camera
        // access back for the app-op settle time.
        try {
            enterForeground()
        } catch (e: RuntimeException) {
            // A plain startService() from the background (a sticky restart) may not enter the
            // foreground on Android 12+. Nothing is lost here: we would leave it anyway.
            Log.w(TAG, "main service: could not enter the foreground-service state: $e")
        }
        leaveForeground()
    }

    /** Leave the foreground-service state; the service stays started and the notification stays. */
    private fun leaveForeground() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            stopForeground(Service.STOP_FOREGROUND_DETACH)
        } else {
            @Suppress("DEPRECATION") stopForeground(false)
        }
        inForeground = false
        try {
            // Android 12+ may defer showing a foreground notification by up to 10 s, and one
            // that leaves the foreground before it was shown is not shown at all: post it again
            // as an ordinary notification so the shutdown action is always there.
            (getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager)
                ?.notify(notificationId, buildServiceNotification())
        } catch (e: RuntimeException) {
            Log.w(TAG, "main service: could not post the service notification: $e")
        }
        if (!detachLogged) {
            detachLogged = true
            Log.i(TAG, "main service: left the foreground-service state, still started")
        }
    }

    override fun onUnbind(intent: Intent?): Boolean {
        Log.d(TAG, "onUnbind")
        watchdog.onClientDisconnected()
        if (isSatellite) {
            // A satellite hosts exactly one client, so its client unbinding IS the end of this
            // process's reason to exist. Tear down rather than idle: the vendor core, the GPU
            // context, the swapchains and the panel's lens refcount all hang off this process,
            // and an idle satellite would keep its slot's memory and its vendor bindings alive
            // until the low-memory killer got round to it.
            Log.i(TAG, "onUnbind: satellite slot $slotIndex lost its client — stopping")
            scheduleSatelliteExit()
            stopSelf()
            // No onRebind: a relaunching client goes back to the broker and gets a fresh
            // process, so it can never inherit half-torn-down vendor state.
            return false
        }
        return true
    }

    /**
     * Bounded wait, then hard exit — the satellite's process must actually go away.
     *
     * `stopSelf()` only guarantees `onDestroy()`; the process itself lingers as an empty process
     * until the platform reclaims it, still holding its vendor core. Worse, `binder.shutdown()`
     * runs the display-processor teardown, which can block on a vendor core-release thread join
     * (displayxr-leia-plugin#39). This timer runs on its own thread precisely so that a hang in
     * that teardown cannot also stall the exit: whatever happens, the process is gone within the
     * grace period, and its resources with it.
     */
    private fun scheduleSatelliteExit() {
        if (exitThread != null) {
            return
        }
        val thread = HandlerThread("dxr-satellite-exit")
        thread.start()
        exitThread = thread
        Handler(thread.looper)
            .postDelayed(
                {
                    Log.i(TAG, "satellite slot $slotIndex exiting (pid ${Process.myPid()})")
                    Process.killProcess(Process.myPid())
                },
                SATELLITE_EXIT_GRACE_MS,
            )
    }

    override fun onRebind(intent: Intent?) {
        Log.d(TAG, "onRebind")
        watchdog.onClientConnected()
    }

    override fun onPrepareShutdown() {
        Log.d(TAG, "onPrepareShutdown")
    }

    override fun onShutdown() {
        Log.d(TAG, "onShutdown")
        // #1245: the MAIN-process service stays RESIDENT once started; only
        // satellites die with their client.
        //
        // Why: a client binds us with bindService(). On OEM ROMs with
        // background-start restrictions (nubia/ZTE AutoLaunchManagerService and
        // friends) the framework refuses to CREATE a service on behalf of another
        // package — "ActivityManager: Skip bringUpServiceLocked ... from callerApp
        // org.chromium.chrome". Binding a service that is ALREADY RUNNING is
        // allowed; creating one is not. So the moment we stopSelf() on idle, the
        // next client — the DisplayXR Browser's inline-3D above all — cannot get
        // us back, gets no runtime socket, and renders flat 2D with no error
        // anywhere. That is exactly the "reinstall breaks the browser" report.
        //
        // Staying resident is also what this runtime does on Windows, where
        // displayxr-service.exe is the always-on orchestrator started at logon
        // (docs/architecture/service-architecture.md). Android now matches it.
        // We are a foreground service with a notification that carries a
        // shutdown action, so the user keeps an explicit way out.
        //
        // Kill switch: `adb shell setprop debug.dxr.service_resident 0` restores
        // the old stop-when-idle behaviour.
        if (!isSatellite && residentModeEnabled()) {
            Log.i(TAG, "onShutdown: main service staying resident (#1245) — clients " +
                "cannot re-create a stopped service on background-restricted ROMs")
            return
        }
        handleShutdown()
    }

    /** #1245 kill switch — `debug.dxr.service_resident=0` opts out. */
    private fun residentModeEnabled(): Boolean {
        val v = systemProperty("debug.dxr.service_resident", "1")
        return v != "0" && !v.equals("false", ignoreCase = true)
    }

    private fun systemProperty(name: String, fallback: String): String =
        try {
            Class.forName("android.os.SystemProperties")
                .getMethod("get", String::class.java, String::class.java)
                .invoke(null, name, fallback) as String
        } catch (_: Throwable) {
            fallback
        }

    private fun handleShutdown(answerForegroundStart: Boolean = false) {
        if (answerForegroundStart && !inForeground) {
            // The notification's shutdown action arrives through startForegroundService(): answer
            // it with startForeground() before stopping, or the platform faults the process.
            try {
                enterForeground()
            } catch (e: RuntimeException) {
                Log.w(TAG, "main service: could not enter the foreground-service state: $e")
            }
        }
        stopForeground(true)
        inForeground = false
        if (idleMode == IdleForegroundPolicy.Mode.DETACH_AFTER_START) {
            try {
                // A detached (or re-posted) notification is not removed by stopForeground().
                (getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager)
                    ?.cancel(notificationId)
            } catch (_: RuntimeException) {}
        }
        stopSelf()
    }

    companion object {
        private const val TAG = "MonadoService"

        /**
         * How long a satellite may take to shut down cleanly before it is killed outright.
         * Generous enough for an ordinary vendor teardown, short enough that a wedged one does
         * not keep a slot (and a vendor core) occupied while the user relaunches.
         */
        private const val SATELLITE_EXIT_GRACE_MS = 3000L
    }
}
