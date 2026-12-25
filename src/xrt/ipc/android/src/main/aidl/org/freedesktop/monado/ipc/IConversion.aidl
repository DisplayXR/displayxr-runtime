// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Binder bootstrap of the runtime APK's `:conversion` service
 *         (ADR-053 decision 5, P5; docs/roadmap/android-lift.md).
 * @ingroup ipc_android
 */

package org.freedesktop.monado.ipc;

/**
 * The bootstrap only: every conversion call (stream create, submit, acquire)
 * goes over the socket `connect` returns, in the conversion link wire
 * (src/xrt/conversion/conv_link_wire.h), with AHardwareBuffers sent on it.
 *
 * Hosted by ConversionService in the `:conversion` process, exported and
 * guarded by the signature permission org.displayxr.permission.CONVERSION.
 * Clients bind it by explicit ComponentName; a `:dxrN` satellite binds with
 * BIND_ABOVE_CLIENT so `:conversion` is kept at least as important as the app
 * whose lifted content is on screen (importance inheritance: device check).
 */
interface IConversion {
    /**
     * One connection: the client end of a fresh socketpair (SOCK_STREAM).
     * The server end is already being served when this returns. The caller
     * then sends HELLO with `wireVersion` and its buffer kind; a major
     * mismatch is refused there, not here.
     *
     * @return null when the conversion core could not start (kill switch,
     *         no memory); the client reports the tasks ABSENT.
     */
    ParcelFileDescriptor connect(int wireVersion);

    /** One line for diagnostics: providers found / usable, live connections. */
    String summary();
}
