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
#include <mutex>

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

	jmethodID report =
	    env->GetStaticMethodID(global, "report", "(Ljava/lang/Object;Ljava/lang/String;IIIZIZ)V");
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

extern "C" bool
android_session_status_report(
    uint32_t session_key, int deployment, uint32_t mode_index, bool display_3d, int tracking, bool visible)
{
	JNIEnv *env = attached_env();
	if (env == nullptr) {
		return false;
	}
	Bridge &b = bridge();
	std::lock_guard<std::mutex> lock(b.mutex);
	if (!resolve(env, b)) {
		return false;
	}
	env->CallStaticVoidMethod(b.clazz, b.report, (jobject)android_globals_get_context(), b.runtime_pkg,
	                          (jint)session_key, (jint)deployment, (jint)mode_index, (jboolean)display_3d,
	                          (jint)tracking, (jboolean)visible);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	return true;
}

extern "C" void
android_session_status_end(uint32_t session_key)
{
	JNIEnv *env = attached_env();
	if (env == nullptr) {
		return;
	}
	Bridge &b = bridge();
	std::lock_guard<std::mutex> lock(b.mutex);
	if (b.clazz == nullptr) {
		return; // never reported, nothing to end
	}
	env->CallStaticVoidMethod(b.clazz, b.end, (jint)session_key);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
	}
}
