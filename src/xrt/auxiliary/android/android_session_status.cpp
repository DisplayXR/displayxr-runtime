// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  JNI bridge to SessionStatusReporter (P2b); see android_session_status.h.
 * @ingroup aux_android
 */

#include "android_session_status.h"
#include "android_globals.h"
#include "android_load_class.hpp"

#include "xrt/xrt_config_android.h"
#include "util/u_logging.h"
#include "os/os_time.h"

#include "wrap/android.app.h"

#include <jni.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

using xrt::auxiliary::android::loadClassFromRuntimeApk;

namespace {

//! A failed lookup is retried at most this often (the context may not exist yet).
constexpr uint64_t RESOLVE_RETRY_NS = 2000 * 1000 * 1000ULL;

struct Bridge
{
	std::mutex mutex;
	jclass clazz = nullptr; //!< global ref
	jmethodID report = nullptr;
	jmethodID end = nullptr;
	jstring runtime_pkg = nullptr; //!< global ref
	uint64_t last_fail_ns = 0;
	bool fail_logged = false;
};

Bridge &
bridge()
{
	static Bridge b;
	return b;
}

JNIEnv *
attached_env()
{
	try {
		jni::init((JavaVM *)android_globals_get_vm());
		return jni::env(); // jnipp's ScopedEnv attaches this thread if needed
	} catch (std::exception const &) {
		return nullptr;
	}
}

bool
resolve_failed(Bridge &b, const char *why)
{
	b.last_fail_ns = os_monotonic_get_ns();
	if (b.last_fail_ns == 0) {
		b.last_fail_ns = 1;
	}
	if (!b.fail_logged) {
		b.fail_logged = true;
		U_LOG_W("android_session_status: %s; the DXR Dashboard will show this session as not known", why);
	}
	return false;
}

//! Call with b.mutex held.
bool
resolve(JNIEnv *env, Bridge &b)
{
	if (b.clazz != nullptr) {
		return true;
	}
	if (b.last_fail_ns != 0 && os_monotonic_get_ns() - b.last_fail_ns < RESOLVE_RETRY_NS) {
		return false;
	}
	void *context = android_globals_get_context();
	if (context == nullptr) {
		return resolve_failed(b, "no Android Context yet");
	}

	jclass global = nullptr;
	try {
		auto loaded =
		    loadClassFromRuntimeApk((jobject)context, "org.freedesktop.monado.ipc.SessionStatusReporter");
		if (loaded.isNull()) {
			return resolve_failed(b, "could not load SessionStatusReporter from " XRT_ANDROID_PACKAGE);
		}
		global = (jclass)env->NewGlobalRef((jclass)loaded.object().getHandle());
	} catch (std::exception const &e) {
		return resolve_failed(b, "SessionStatusReporter lookup threw");
	}
	if (global == nullptr) {
		return resolve_failed(b, "NewGlobalRef on SessionStatusReporter failed");
	}

	jmethodID report = env->GetStaticMethodID(global, "report", "(Ljava/lang/Object;Ljava/lang/String;IIIZIZZ)V");
	if (report == nullptr) {
		env->ExceptionClear();
	}
	jmethodID end = env->GetStaticMethodID(global, "end", "(I)V");
	if (end == nullptr) {
		env->ExceptionClear();
	}
	jstring pkg_local = env->NewStringUTF(XRT_ANDROID_PACKAGE);
	if (report == nullptr || end == nullptr || pkg_local == nullptr) {
		env->DeleteGlobalRef(global);
		if (pkg_local != nullptr) {
			env->DeleteLocalRef(pkg_local);
		}
		return resolve_failed(b, "SessionStatusReporter methods not found (runtime APK too old?)");
	}
	b.runtime_pkg = (jstring)env->NewGlobalRef(pkg_local);
	env->DeleteLocalRef(pkg_local);
	b.clazz = global;
	b.report = report;
	b.end = end;
	return true;
}

} // namespace

/*
 * Every JNI call runs on ONE worker thread. The first call loads SessionStatusReporter
 * from the runtime APK (createPackageContext + class loader), which measured ~40 ms on a
 * Lume phone: done on the caller it delayed xrBeginSession by that much. Callers now only
 * queue a command; nothing here can block an app thread.
 */
namespace {

struct Cmd
{
	bool end;
	uint32_t key;
	int deployment;
	uint32_t mode;
	bool d3;
	int tracking;
	bool visible;
	bool focused;
};

struct Worker
{
	std::mutex m;
	std::condition_variable cv;
	std::deque<Cmd> q;
	bool started = false;
};

Worker &
worker()
{
	static Worker w;
	return w;
}

constexpr size_t MAX_QUEUED = 64; //!< a stuck JVM cannot grow the queue without limit

void
run_cmd(JNIEnv *env, const Cmd &c)
{
	Bridge &b = bridge();
	std::lock_guard<std::mutex> lock(b.mutex);
	if (c.end) {
		if (b.clazz == nullptr) {
			return; // never reported, nothing to end
		}
		env->CallStaticVoidMethod(b.clazz, b.end, (jint)c.key);
	} else {
		if (!resolve(env, b)) {
			return;
		}
		env->CallStaticVoidMethod(b.clazz, b.report, (jobject)android_globals_get_context(), b.runtime_pkg,
		                          (jint)c.key, (jint)c.deployment, (jint)c.mode, (jboolean)c.d3,
		                          (jint)c.tracking, (jboolean)c.visible, (jboolean)c.focused);
	}
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
	}
}

void
worker_main()
{
	JNIEnv *env = attached_env(); // attaches this thread once, for its lifetime
	Worker &w = worker();
	for (;;) {
		Cmd c;
		{
			std::unique_lock<std::mutex> lock(w.m);
			w.cv.wait(lock, [&] { return !w.q.empty(); });
			c = w.q.front();
			w.q.pop_front();
		}
		if (env != nullptr) {
			run_cmd(env, c);
		}
	}
}

void
enqueue(const Cmd &c)
{
	Worker &w = worker();
	{
		std::lock_guard<std::mutex> lock(w.m);
		if (!w.started) {
			w.started = true;
			std::thread(worker_main).detach();
		}
		if (w.q.size() >= MAX_QUEUED) {
			w.q.pop_front(); // drop the oldest; reports are states, the newest wins
		}
		w.q.push_back(c);
	}
	w.cv.notify_one();
}

} // namespace

extern "C" bool
android_session_status_report(uint32_t session_key,
                              int deployment,
                              uint32_t mode_index,
                              bool display_3d,
                              int tracking,
                              bool visible,
                              bool focused)
{
	if (android_globals_get_vm() == nullptr || android_globals_get_context() == nullptr) {
		return false; // nothing to report through yet; the caller retries on a later change
	}
	enqueue(Cmd{false, session_key, deployment, mode_index, display_3d, tracking, visible, focused});
	return true;
}

extern "C" void
android_session_status_end(uint32_t session_key)
{
	enqueue(Cmd{true, session_key, 0, 0, false, -1, false});
}
