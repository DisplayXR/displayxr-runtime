// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Reports this process's OpenXR sessions to the runtime's session registry (P2b).
 * @author David Fattal
 */
package org.freedesktop.monado.ipc;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import android.util.Log;

import androidx.annotation.Keep;

import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Called from native code in the APP's process (android_session_status.cpp), loaded from the
 * runtime APK the same way MiniWindowLayout is, so apps ship nothing for it.
 *
 * <p>Rules:
 *
 * <ul>
 *   <li>Never blocks the caller: every call hands off to one background thread.
 *   <li>Fire-and-forget: ISessionRegistry is oneway, so a frozen or busy runtime process
 *       cannot stall the app.
 *   <li>BIND_WAIVE_PRIORITY: binding never raises the runtime's or the app's importance.
 *   <li>If the registry restarts, the latest state of every live session is sent again.
 * </ul>
 */
@Keep
public final class SessionStatusReporter {
    private static final String TAG = "DXR-session-status";

    private static final ExecutorService EXECUTOR =
            Executors.newSingleThreadExecutor(
                    r -> {
                        Thread t = new Thread(r, "dxr-session-status");
                        t.setDaemon(true);
                        return t;
                    });

    /** One per process: the registry drops this process's sessions when it dies. */
    private static final IBinder PROCESS_TOKEN = new Binder();

    /** Latest state per live session (touched only on EXECUTOR). */
    private static final Map<Integer, int[]> LATEST = new HashMap<>();

    private static ISessionRegistry registry = null;
    private static boolean binding = false;
    private static Context appContext = null;
    private static String runtimePackage = null;

    private static final ServiceConnection CONNECTION =
            new ServiceConnection() {
                @Override
                public void onServiceConnected(ComponentName name, IBinder service) {
                    EXECUTOR.execute(
                            () -> {
                                registry = ISessionRegistry.Stub.asInterface(service);
                                for (Map.Entry<Integer, int[]> e : LATEST.entrySet()) {
                                    send(e.getKey(), e.getValue());
                                }
                            });
                }

                @Override
                public void onServiceDisconnected(ComponentName name) {
                    // BIND_AUTO_CREATE brings it back and calls onServiceConnected again.
                    EXECUTOR.execute(() -> registry = null);
                }
            };

    private SessionStatusReporter() {}

    /**
     * @param deployment 0 = in-process, 1 = IPC.
     * @param tracking -1 not known, 0 no viewer, 1 viewer tracked.
     */
    @Keep
    public static void report(
            Object context,
            String runtimePkg,
            int sessionKey,
            int deployment,
            int modeIndex,
            boolean display3d,
            int tracking,
            boolean visible,
            boolean focused) {
        final int[] state = {
            deployment, modeIndex, display3d ? 1 : 0, tracking, visible ? 1 : 0, focused ? 1 : 0
        };
        EXECUTOR.execute(
                () -> {
                    LATEST.put(sessionKey, state);
                    if (!ensureBound(context, runtimePkg)) return;
                    send(sessionKey, state);
                });
    }

    @Keep
    public static void end(int sessionKey) {
        EXECUTOR.execute(
                () -> {
                    if (LATEST.remove(sessionKey) == null) return;
                    ISessionRegistry r = registry;
                    if (r == null) return;
                    try {
                        r.end(PROCESS_TOKEN, sessionKey);
                    } catch (RemoteException e) {
                        registry = null;
                    }
                });
    }

    private static void send(int sessionKey, int[] s) {
        ISessionRegistry r = registry;
        if (r == null || appContext == null) return;
        try {
            r.report(
                    PROCESS_TOKEN,
                    appContext.getPackageName(),
                    android.os.Process.myPid(),
                    sessionKey,
                    s[0],
                    s[1],
                    s[2] != 0,
                    s[3],
                    s[4] != 0,
                    s[5] != 0);
        } catch (RemoteException e) {
            registry = null;
        }
    }

    private static boolean ensureBound(Object context, String runtimePkg) {
        if (registry != null) return true;
        if (binding) return false; // onServiceConnected flushes LATEST
        if (!(context instanceof Context) || runtimePkg == null) return false;
        Context ctx = ((Context) context).getApplicationContext();
        if (ctx == null) ctx = (Context) context;
        appContext = ctx;
        runtimePackage = runtimePkg;
        Intent intent =
                new Intent()
                        .setComponent(
                                new ComponentName(runtimePkg, SessionRegistryService.CLASS_NAME));
        try {
            binding =
                    ctx.bindService(
                            intent,
                            CONNECTION,
                            Context.BIND_AUTO_CREATE | Context.BIND_WAIVE_PRIORITY);
        } catch (SecurityException e) {
            Log.w(TAG, "could not bind the session registry: " + e.getMessage());
            binding = false;
        }
        if (!binding) Log.w(TAG, "session registry not bound; status stays unknown");
        return false;
    }
}
