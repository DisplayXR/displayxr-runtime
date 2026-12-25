// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Kotlin face of libdisplayxr-conversion.so (ADR-053 P5).
 */
package org.freedesktop.monado.openxr_runtime

/**
 * The conversion core of the `:conversion` process (src/xrt/targets/conversion-lib). Only
 * [ConversionService] touches it, and only in that process: no other runtime process loads a
 * conversion provider.
 */
object ConversionNative {
    init {
        System.loadLibrary("displayxr-conversion")
    }

    /**
     * Create the core, find and probe the `libdxrc<NNN>_<id>.so` providers in this APK, start the
     * link server. Idempotent. Blocking (a provider's probe is bounded at 100 ms by contract); call
     * off the main thread.
     */
    @JvmStatic external fun nativeStart(cacheDir: String): Boolean

    /**
     * Serve one connection on [fd] (ownership taken: a ParcelFileDescriptor.detachFd()). Returns 0
     * or a negative xrt_result_t.
     */
    @JvmStatic external fun nativeServe(fd: Int): Int

    /** One diagnostic line: providers found / usable, live connections. */
    @JvmStatic external fun nativeSummary(): String
}
