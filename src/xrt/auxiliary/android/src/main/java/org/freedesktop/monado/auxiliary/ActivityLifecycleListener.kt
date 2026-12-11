// Copyright 2022, Qualcomm Innovation Center, Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Class that listens to activity lifecycle change event.
 * @author Jarvis Huang
 * @ingroup aux_android_java
 */
package org.freedesktop.monado.auxiliary

import android.app.Activity
import android.app.Application
import android.os.Bundle
import android.util.Log
import android.view.ViewTreeObserver
import androidx.annotation.Keep
import java.lang.ref.WeakReference

/** Monitor activity lifecycle of application. */
@Keep
class ActivityLifecycleListener(private val nativePtr: Long) :
    Application.ActivityLifecycleCallbacks {

    /** Cleared by [unregisterCallback]: after it, [nativePtr] may be freed. */
    @Volatile private var live = true

    /** The Activity whose window focus is watched, and its listener (UI thread only). */
    private var focusActivity: WeakReference<Activity>? = null
    private var focusListener: ViewTreeObserver.OnWindowFocusChangeListener? = null

    /** Register callback with [Application] from given [activity] object. */
    fun registerCallback(activity: Activity) {
        activity.application.registerActivityLifecycleCallbacks(this)
        // The Activity is usually resumed already, so no onActivityResumed comes for it.
        watchFocus(activity)
    }

    /** Unregister callback with [Application] from given [activity] object. */
    fun unregisterCallback(activity: Activity) {
        live = false
        activity.application.unregisterActivityLifecycleCallbacks(this)
        activity.runOnUiThread { unwatchFocus() }
    }

    /**
     * Report the window focus of [activity], the most recently resumed one.
     *
     * Window focus is what says which app the user is in: in split screen or freeform several
     * Activities are resumed at once, but only one window has input focus.
     */
    private fun watchFocus(activity: Activity) {
        activity.runOnUiThread {
            if (!live || focusActivity?.get() === activity) return@runOnUiThread
            unwatchFocus()
            val decor = activity.window?.decorView ?: return@runOnUiThread
            val listener =
                ViewTreeObserver.OnWindowFocusChangeListener { hasFocus ->
                    if (live) nativeOnWindowFocusChanged(nativePtr, activity, hasFocus)
                }
            decor.viewTreeObserver.addOnWindowFocusChangeListener(listener)
            focusActivity = WeakReference(activity)
            focusListener = listener
            if (live) nativeOnWindowFocusChanged(nativePtr, activity, decor.hasWindowFocus())
        }
    }

    /** UI thread only. */
    private fun unwatchFocus() {
        val activity = focusActivity?.get()
        val listener = focusListener
        focusActivity = null
        focusListener = null
        if (activity == null || listener == null) return
        val observer = activity.window?.decorView?.viewTreeObserver ?: return
        if (observer.isAlive) observer.removeOnWindowFocusChangeListener(listener)
    }

    override fun onActivityCreated(activity: Activity, savedInstanceState: Bundle?) {
        Log.i(TAG, "$activity onActivityCreated")
        nativeOnActivityCreated(nativePtr, activity)
    }

    override fun onActivityStarted(activity: Activity) {
        Log.i(TAG, "$activity onActivityStarted")
        nativeOnActivityStarted(nativePtr, activity)
    }

    override fun onActivityResumed(activity: Activity) {
        Log.i(TAG, "$activity onActivityResumed")
        nativeOnActivityResumed(nativePtr, activity)
        watchFocus(activity)
    }

    override fun onActivityPaused(activity: Activity) {
        Log.i(TAG, "$activity onActivityPaused")
        nativeOnActivityPaused(nativePtr, activity)
    }

    override fun onActivityStopped(activity: Activity) {
        Log.i(TAG, "$activity onActivityStopped")
        nativeOnActivityStopped(nativePtr, activity)
    }

    override fun onActivitySaveInstanceState(activity: Activity, outState: Bundle) {
        Log.i(TAG, "$activity onActivitySaveInstanceState")
        nativeOnActivitySaveInstanceState(nativePtr, activity)
    }

    override fun onActivityDestroyed(activity: Activity) {
        Log.i(TAG, "$activity onActivityDestroyed")
        nativeOnActivityDestroyed(nativePtr, activity)
        if (focusActivity?.get() === activity) unwatchFocus()
    }

    private external fun nativeOnActivityCreated(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivityStarted(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivityResumed(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivityPaused(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivityStopped(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivitySaveInstanceState(nativePtr: Long, activity: Activity)

    private external fun nativeOnActivityDestroyed(nativePtr: Long, activity: Activity)

    private external fun nativeOnWindowFocusChanged(
        nativePtr: Long,
        activity: Activity,
        hasFocus: Boolean,
    )

    companion object {
        const val TAG = "ActivityLifecycleListener"
    }
}
