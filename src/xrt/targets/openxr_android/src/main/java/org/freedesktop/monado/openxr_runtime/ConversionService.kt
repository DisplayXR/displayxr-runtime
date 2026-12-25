// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The `:conversion` bound service: one conversion core per device
 *         (ADR-053 decision 5, P5; docs/roadmap/android-lift.md).
 */
package org.freedesktop.monado.openxr_runtime

import android.app.Service
import android.content.Intent
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.util.Log
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.freedesktop.monado.ipc.IConversion

/**
 * Hosts the conversion core and every conversion provider of the runtime APK in the `:conversion`
 * process (android:process in the manifest), so each per-client `:dxrN` satellite and in-process
 * session reaches ONE model per device instead of loading its own (the shape ADR-049 rejected).
 *
 * Exported, guarded by the signature permission `org.displayxr.permission.CONVERSION`. The binder
 * is only a bootstrap: [IConversion.connect] returns one end of a socketpair and every conversion
 * call goes over that socket (src/xrt/conversion/conv_link_wire.h).
 *
 * Not a foreground service: it lives while a client is bound. Whether a bound `:conversion` stays
 * unfrozen under the vendor freezer while its client is foreground is a device check
 * (android-lift.md §Risks).
 */
class ConversionService : Service() {
    companion object {
        private const val TAG = "DXR-Conversion"
        private const val START_TIMEOUT_MS = 5000L
    }

    private val started = CountDownLatch(1)
    @Volatile private var startOk = false

    override fun onCreate() {
        super.onCreate()
        // Off the main thread: provider probes may take up to 100 ms each.
        Thread(
                {
                    startOk =
                        try {
                            ConversionNative.nativeStart(cacheDir.absolutePath)
                        } catch (t: Throwable) {
                            Log.e(TAG, "conversion core failed to start", t)
                            false
                        }
                    Log.i(
                        TAG,
                        "conversion core: ${if (startOk) "up" else "NOT started"}; " + summarySafe(),
                    )
                    started.countDown()
                },
                "dxr-conversion-start",
            )
            .start()
    }

    private fun summarySafe(): String =
        try {
            ConversionNative.nativeSummary()
        } catch (t: Throwable) {
            "summary unavailable: ${t.message}"
        }

    private val binder =
        object : IConversion.Stub() {
            override fun connect(wireVersion: Int): ParcelFileDescriptor? {
                if (!started.await(START_TIMEOUT_MS, TimeUnit.MILLISECONDS) || !startOk) {
                    Log.w(TAG, "connect: the conversion core is not running")
                    return null
                }
                val pair = ParcelFileDescriptor.createSocketPair()
                val rc = ConversionNative.nativeServe(pair[0].detachFd())
                if (rc != 0) {
                    Log.w(TAG, "connect: refused ($rc)")
                    pair[1].close()
                    return null
                }
                Log.i(
                    TAG,
                    "connect: wire 0x${Integer.toHexString(wireVersion)} from uid ${android.os.Binder.getCallingUid()}",
                )
                return pair[1]
            }

            override fun summary(): String {
                started.await(START_TIMEOUT_MS, TimeUnit.MILLISECONDS)
                return summarySafe()
            }
        }

    override fun onBind(intent: Intent?): IBinder = binder
}
