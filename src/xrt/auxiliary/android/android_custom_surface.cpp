// Copyright 2020, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Implementation of native code for Android custom surface.
 * @author Rylie Pavlik <rylie.pavlik@collabora.com>
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @ingroup aux_android
 */

#include "android_custom_surface.h"
#include "android_globals.h"
#include "android_load_class.hpp"

#include "xrt/xrt_config_android.h"
#include "xrt/xrt_input_plugin.h"
#include "util/u_logging.h"
#include "util/u_pointer_sink.h"

#include "wrap/android.content.h"
#include "wrap/android.hardware.display.h"
#include "wrap/android.provider.h"
#include "wrap/android.view.h"
#include "wrap/android.graphics.h"
#include "org.freedesktop.monado.auxiliary.hpp"

#include <android/native_window_jni.h>
#include <sys/system_properties.h>

// P0 transparency spike (#568): make the OOP overlay window non-opaque so the
// live screen shows through the weaved content. Layer A replaces this sysprop
// gate with the per-session transparent_background flag.
static bool
android_transparent_requested(void)
{
	// #558 per-app: transparency follows overlay mode (see-through overlay app),
	// set per-session in android_globals; debug.dxr.transparent is a dev override.
	if (android_globals_get_overlay_mode()) {
		return true;
	}
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.transparent", value) > 0) {
		return value[0] == '1' || value[0] == 't' || value[0] == 'T' || value[0] == 'y' || value[0] == 'Y';
	}
	return false;
}

using wrap::android::content::Context;
using wrap::android::graphics::PixelFormat;
using wrap::android::hardware::display::DisplayManager;
using wrap::android::provider::Settings;
using wrap::android::view::Display;
using wrap::android::view::SurfaceHolder;
using wrap::android::view::WindowManager_LayoutParams;
using wrap::org::freedesktop::monado::auxiliary::MonadoView;
using xrt::auxiliary::android::loadClassFromRuntimeApk;

/*
 * #1367: the in-process hosted view reports its on-screen rect here (see
 * MonadoView.reportsRectToNative). Same sink as xrSetAndroidWindowGeometryDXR,
 * so the compositor's per-window Kooima, the DP's phase origin and the 2D
 * backdrop crop all pick it up unchanged. Registered with RegisterNatives
 * because the runtime .so is dlopen'ed by the OpenXR loader: ART only resolves
 * `Java_*` symbols in libraries loaded through the class's own classloader,
 * which this one never is.
 */
static void
jni_window_rect_changed(JNIEnv * /*env*/,
                        jclass /*clazz*/,
                        jlong /*native_pointer*/,
                        jint x,
                        jint y,
                        jint w,
                        jint h,
                        jint display_id,
                        jint disp_w,
                        jint disp_h)
{
	if (w <= 0 || h <= 0) {
		return;
	}
	android_globals_set_window_screen_rect(x, y, (uint32_t)w, (uint32_t)h, display_id,
	                                       disp_w > 0 ? (uint32_t)disp_w : 0u,
	                                       disp_h > 0 ? (uint32_t)disp_h : 0u);
}

/*
 * #132: the hosted view's touch, one platform-neutral event per pointer, into
 * the runtime's pointer-event queue. The touch input provider drains it through
 * the host iface (poll_pointer_events) and turns it into the rig + an emulated
 * controller; nothing here interprets a gesture. The app-owned-surface path
 * lands in the same queue from xrSubmitAndroidInputEventDXR.
 */
static void
jni_touch_event(JNIEnv * /*env*/,
                jclass /*clazz*/,
                jlong /*native_pointer*/,
                jint action,
                jint pointer_id,
                jfloat x,
                jfloat y,
                jint count,
                jint surface_w,
                jint surface_h,
                jlong event_time_ns)
{
	if (action < XRT_INPUT_POINTER_ACTION_DOWN || action > XRT_INPUT_POINTER_ACTION_CANCEL) {
		return;
	}
	struct xrt_input_pointer_event ev = {};
	ev.struct_size = sizeof(ev);
	ev.action = (uint32_t)action;
	ev.timestamp_ns = (int64_t)event_time_ns;
	ev.pointer_id = pointer_id >= 0 ? (uint32_t)pointer_id : 0u;
	ev.pointer_count = count >= 0 ? (uint32_t)count : 0u;
	ev.x = x;
	ev.y = y;
	ev.surface_width = surface_w > 0 ? (uint32_t)surface_w : 0u;
	ev.surface_height = surface_h > 0 ? (uint32_t)surface_h : 0u;
	u_pointer_sink_push(&ev);
}

static void
register_window_rect_native(jobject view)
{
	static const JNINativeMethod methods[] = {
	    {"nativeWindowRectChanged", "(JIIIIIII)V", (void *)&jni_window_rect_changed},
	    {"nativeTouchEvent", "(JIIFFIIIJ)V", (void *)&jni_touch_event},
	};
	JNIEnv *env = jni::env();
	jclass clazz = env->GetObjectClass(view);
	const jint rc = env->RegisterNatives(clazz, methods, 2);
	env->DeleteLocalRef(clazz);
	if (rc != JNI_OK) {
		// An older MonadoView without the methods (mismatched AAR) — the
		// Java side catches the UnsatisfiedLinkError and stops polling /
		// publishing; nothing else depends on this. Registration is
		// all-or-nothing, so an AAR that predates nativeTouchEvent (#132)
		// loses the rect report too — the two ship together.
		env->ExceptionClear();
		U_LOG_W(
		    "android_custom_surface: could not register nativeWindowRectChanged / nativeTouchEvent — "
		    "hosted window rect and touch will not be published (#1367, #132)");
	}
}

struct android_custom_surface
{
	explicit android_custom_surface();
	~android_custom_surface();

	MonadoView monadoView{};
	jni::Class monadoViewClass{};
};


android_custom_surface::android_custom_surface() {}

android_custom_surface::~android_custom_surface()
{
	// Tell Java that native code is done with this.
	try {
		MonadoView::removeFromWindow(monadoView);
		if (!monadoView.isNull()) {
			monadoView.markAsDiscardedByNative();
		}
	} catch (std::exception const &e) {
		// Must catch and ignore any exceptions in the destructor!
		U_LOG_E("Failure while marking MonadoView as discarded: %s", e.what());
	}
}

struct android_custom_surface *
android_custom_surface_async_start(
    struct _JavaVM *vm, void *context, int32_t display_id, const char *surface_title, int32_t preferred_display_mode_id,
                                   bool span_system_bars)
{
	jni::init(vm);
	try {
		auto clazz = loadClassFromRuntimeApk((jobject)context, MonadoView::getFullyQualifiedTypeName());
		if (clazz.isNull()) {
			U_LOG_E("Could not load class '%s' from package '%s'", MonadoView::getFullyQualifiedTypeName(),
			        XRT_ANDROID_PACKAGE);
			return nullptr;
		}

		// Teach the wrapper our class before we start to use it.
		MonadoView::staticInitClass((jclass)clazz.object().getHandle());
		std::unique_ptr<android_custom_surface> ret = std::make_unique<android_custom_surface>();

		// the 0 is to avoid this being considered "temporary" and to
		// create a global ref.
		ret->monadoViewClass = jni::Class((jclass)clazz.object().getHandle(), 0);

		if (ret->monadoViewClass.isNull()) {
			U_LOG_E("monadoViewClass was null");
			return nullptr;
		}

		std::string clazz_name = ret->monadoViewClass.getName();
		if (clazz_name != MonadoView::getFullyQualifiedTypeName()) {
			U_LOG_E("Unexpected class name: %s", clazz_name.c_str());
			return nullptr;
		}

		Context ctx = Context((jobject)context);
		Context displayContext;
		int32_t type = 0;
		// Not focusable. In-process (TYPE_APPLICATION) the overlay stays TOUCHABLE
		// on purpose: it sits on top of the app's NativeActivity (which gets no
		// touchable frame), so it's the only window that can receive touch, and
		// MonadoView forwards every touch to the host Activity's dispatchTouchEvent
		// (#499, e.g. cube_handle_vk_android).
		int32_t flags =
		    WindowManager_LayoutParams::FLAG_FULLSCREEN() | WindowManager_LayoutParams::FLAG_NOT_FOCUSABLE();
		if (span_system_bars) {
			// FLAG_LAYOUT_IN_SCREEN (0x100) | FLAG_LAYOUT_NO_LIMITS (0x200):
			// lay the window out over the FULL panel, ignoring system-bar
			// insets (no jni-wrap accessors for these; the constants are
			// stable public API). See the header comment.
			flags |= 0x00000100 | 0x00000200;
		}

		if (android_globals_is_instance_of_activity(android_globals_get_vm(), context)) {
			displayContext = ctx;
			type = WindowManager_LayoutParams::TYPE_APPLICATION();
		} else {
			// Out of process mode (service-owned overlay over the live launcher,
			// #558). Determine which display should be used.
			DisplayManager dm = DisplayManager(ctx.getSystemService(Context::DISPLAY_SERVICE()));
			Display display = dm.getDisplay(display_id);
			displayContext = ctx.createDisplayContext(display);
			type = WindowManager_LayoutParams::TYPE_APPLICATION_OVERLAY();
			// #558: the service overlay floats over the LIVE launcher, so it MUST
			// pass touches through — otherwise it eats every tap (launcher, system
			// dialogs like the battery-optimization prompt, everything). The
			// per-region touchable API that would pass-through-except-the-tiger is
			// @hide and this ROM blocks the reflection bypass, so use
			// FLAG_NOT_TOUCHABLE (full passthrough). Android clamps such an overlay
			// to <=0.80 window alpha (anti-tapjacking) — that only DIMS the weave; it
			// does NOT flatten the 3D (the earlier "flat" was MANAGED NoFaceMode,
			// since fixed). Tiger touch comes from a separate small input overlay.
			flags |= WindowManager_LayoutParams::FLAG_NOT_TOUCHABLE();
		}

		int32_t width = 0;
		int32_t height = 0;
		if (preferred_display_mode_id < 0) {
			preferred_display_mode_id = 0;
		} else if (preferred_display_mode_id > 0) {
			// Preferred display mode ID of 0 is used to indicate no preference in the layout params.
			// Display mode id is either 0-based or 1-based depending on the API
			width = MonadoView::getDisplayModeIdWidth(displayContext, display_id,
			                                          preferred_display_mode_id - 1);
			height = MonadoView::getDisplayModeIdHeight(displayContext, display_id,
			                                            preferred_display_mode_id - 1);
			if ((width == 0) || (height == 0)) {
				U_LOG_W("Invalid preferred display mode id %d. Use default", preferred_display_mode_id);
				preferred_display_mode_id = 0;
			} else {
				U_LOG_D("Setting mode id %d, width=%d, height=%d", preferred_display_mode_id, width,
				        height);
			}
		}

		auto lp = [&] {
			if (preferred_display_mode_id > 0) {
				// When specifying a preferred mode id, need to explicitly set the width/height as well
				return WindowManager_LayoutParams::construct(width, height, type, flags,
				                                             PixelFormat::OPAQUE());
			} else {
				return WindowManager_LayoutParams::construct(type, flags);
			}
		}();
		lp.setTitle(surface_title);
		if (android_transparent_requested()) {
			// PixelFormat.TRANSLUCENT == -3; makes the overlay window non-opaque
			// so SurfaceFlinger blends the SurfaceView's alpha over the screen.
			lp.object().set("format", (int32_t)-3);
			U_LOG_W("android_custom_surface: TRANSLUCENT overlay window (#568 transparency spike)");
		}
		ret->monadoView = MonadoView::attachToWindow(displayContext, ret.get(), lp);
		// Register on the class of the view we actually got, not on `clazz`: the
		// runtime APK's classes are loaded through more than one classloader in
		// the app process (#507), JNI natives bind per Class object, and the
		// wrapper's static class may be an earlier load than this one.
		register_window_rect_native(ret->monadoView.object().getHandle());
		lp.object().set("preferredDisplayModeId", preferred_display_mode_id);

		return ret.release();
	} catch (std::exception const &e) {
		U_LOG_E(
		    "Could not start attaching our custom surface to activity: "
		    "%s",
		    e.what());
		return nullptr;
	}
}

void
android_custom_surface_destroy(struct android_custom_surface **ptr_custom_surface)
{
	if (ptr_custom_surface == NULL) {
		return;
	}
	struct android_custom_surface *custom_surface = *ptr_custom_surface;
	if (custom_surface == NULL) {
		return;
	}
	delete custom_surface;
	*ptr_custom_surface = NULL;
}

ANativeWindow *
android_custom_surface_wait_get_surface(struct android_custom_surface *custom_surface, uint64_t timeout_ms)
{
	SurfaceHolder surfaceHolder{};
	try {
		surfaceHolder = custom_surface->monadoView.waitGetSurfaceHolder(timeout_ms);

	} catch (std::exception const &e) {
		// do nothing right now.
		U_LOG_E(
		    "Could not wait for our custom surface: "
		    "%s",
		    e.what());
		return nullptr;
	}

	if (surfaceHolder.isNull()) {
		return nullptr;
	}
	auto surf = surfaceHolder.getSurface();
	if (surf.isNull()) {
		return nullptr;
	}

	// If the periodic pull (android_custom_surface_refresh_window) already
	// published this surface's ANativeWindow, reuse it. #507
	//
	// #1040: return an OWNED reference either way — every caller of this
	// function hands the result straight to android_globals_store_window(),
	// which now consumes one reference. Handing back the published pointer
	// unreferenced made that store release a reference nobody had taken.
	{
		uint64_t gen = 0;
		bool valid = false;
		struct _ANativeWindow *published = android_globals_acquire_window(&gen, &valid);
		if (published != nullptr) {
			if (valid) {
				return (ANativeWindow *)published;
			}
			ANativeWindow_release((ANativeWindow *)published);
		}
	}

	/*
	 * #1310: `makeLocalReference()` is `NewLocalRef` — it hands us a JNI LOCAL
	 * reference that `ANativeWindow_fromSurface` reads but does NOT consume, so
	 * it must be deleted explicitly. Both callers of this file run on
	 * long-lived JVM-ATTACHED native threads that never return to Java, so no
	 * frame is ever popped for us and every leaked ref accumulates for the life
	 * of the process. See the sibling site in
	 * `android_custom_surface_refresh_window()`, which leaks once per
	 * `xrPollEvent` — i.e. per frame.
	 */
	jobject surf_local = surf.object().makeLocalReference();
	ANativeWindow *win = ANativeWindow_fromSurface(jni::env(), surf_local);
	jni::env()->DeleteLocalRef(surf_local);
	if (win == nullptr) {
		return nullptr;
	}

	/*
	 * #1146: TWO references, not one.
	 *
	 * `ANativeWindow_fromSurface` produced exactly ONE reference. #1040 fixed
	 * the reuse branch above to hand the caller its own, but left this branch
	 * transferring that single reference TWICE: once into the globals here,
	 * and again to the caller — whose `android_globals_store_window()` then
	 * consumed it (`set_window` drops the window it replaces, which is this
	 * same pointer). The globals were left holding a pointer with no
	 * reference behind it, so the Java Surface's own reference became the
	 * last one. On background the SurfaceView dropped it, the ANativeWindow
	 * was freed, and the next publish on resume ran
	 * `ANativeWindow_release()` over freed memory:
	 * SIGSEGV in RefBase::decStrong, mRefs == 0.
	 *
	 * So: publish one reference, then acquire a second for the caller. Both
	 * branches of this function now obey the same contract — the returned
	 * pointer is OWNED by the caller and is independent of whatever the
	 * globals hold.
	 */
	android_globals_set_window((struct _ANativeWindow *)win);
	ANativeWindow_acquire(win);
	return win;
}

void
android_custom_surface_refresh_window(struct android_custom_surface *custom_surface)
{
	if (custom_surface == NULL) {
		return;
	}

	// Pull the current SurfaceView surface (non-blocking). The Java
	// surfaceCreated/Changed/Destroyed callbacks keep currentSurfaceHolder up to
	// date, so a null holder means "backgrounded" and a non-null one means a live
	// (possibly brand-new, post-resume) surface. This is the robust alternative to
	// JNI surface-callback registration, which the in-process runtime's multiple
	// MonadoView classloaders make unreliable. #507
	SurfaceHolder holder{};
	try {
		holder = custom_surface->monadoView.waitGetSurfaceHolder(0);
	} catch (std::exception const &e) {
		return;
	}

	if (holder.isNull()) {
		// Surface gone — mark invalid so the compositor tears its VkSurfaceKHR down
		// instead of presenting to a dead window.
		android_globals_clear_window();
		return;
	}
	auto surf = holder.getSurface();
	if (surf.isNull()) {
		android_globals_clear_window();
		return;
	}

	/*
	 * #1310: delete the local ref — see the note at the sibling site above.
	 * THIS is the one that actually killed apps: `oxr_session_poll()` calls
	 * this every tick, so it leaked one `android.view.Surface` local reference
	 * PER FRAME on a thread whose local frame is never popped. At ~60 fps the
	 * table hits its 16,777,216 ceiling in roughly 77 hours and ART aborts the
	 * process:
	 *
	 *   JNI ERROR (app bug): local reference table overflow (max=16777216)
	 *     16777215: 0x131c1e58 android.view.Surface   <- the SAME object, 16.7M times
	 *
	 * Note the early-return below must not skip the delete, which is why the
	 * ref is released here rather than after the dedupe check.
	 */
	jobject surf_local = surf.object().makeLocalReference();
	ANativeWindow *win = ANativeWindow_fromSurface(jni::env(), surf_local);
	jni::env()->DeleteLocalRef(surf_local);
	if (win == nullptr) {
		return;
	}

	// Dedupe vs the currently published window: ANativeWindow_fromSurface returns
	// the same pointer for an unchanged Surface, so drop the extra ref and skip
	// when nothing changed. A genuinely new surface (resume) has a different
	// pointer (or the current one is invalid) and is published for the compositor
	// to adopt + rebuild from.
	struct _ANativeWindow *cur = nullptr;
	bool cur_valid = false;
	android_globals_get_window_state(&cur, nullptr, &cur_valid);
	if (cur_valid && (struct _ANativeWindow *)win == cur) {
		ANativeWindow_release(win);
		return;
	}

	android_globals_set_window((struct _ANativeWindow *)win);
}

bool
android_custom_surface_get_display_metrics(struct _JavaVM *vm,
                                           void *context,
                                           struct xrt_android_display_metrics *out_metrics)
{
	jni::init(vm);

	try {
		auto clazz = loadClassFromRuntimeApk((jobject)context, MonadoView::getFullyQualifiedTypeName());
		if (clazz.isNull()) {
			U_LOG_E("Could not load class '%s' from package '%s'", MonadoView::getFullyQualifiedTypeName(),
			        XRT_ANDROID_PACKAGE);
			return false;
		}

		// Teach the wrapper our class before we start to use it.
		MonadoView::staticInitClass((jclass)clazz.object().getHandle());

		jni::Object displayMetrics = MonadoView::getDisplayMetrics(Context((jobject)context));
		//! @todo implement non-deprecated codepath for api 30+
		float displayRefreshRate = MonadoView::getDisplayRefreshRate(Context((jobject)context));
		if (displayRefreshRate == 0.0) {
			U_LOG_W("Could not get refresh rate, returning 60hz");
			displayRefreshRate = 60.0f;
		}
		std::vector<float> supported_refresh_rates =
		    MonadoView::getSupportedRefreshRates(Context((jobject)context));

		struct xrt_android_display_metrics metrics = {
		    .width_pixels = displayMetrics.get<int>("widthPixels"),
		    .height_pixels = displayMetrics.get<int>("heightPixels"),
		    .density_dpi = displayMetrics.get<int>("densityDpi"),
		    .density = displayMetrics.get<float>("density"),
		    .scaled_density = displayMetrics.get<float>("scaledDensity"),
		    .xdpi = displayMetrics.get<float>("xdpi"),
		    .ydpi = displayMetrics.get<float>("ydpi"),
		    .refresh_rate = displayRefreshRate,
		    .refresh_rates = {},
		    .refresh_rate_count = (uint32_t)supported_refresh_rates.size(),
		};
		for (int i = 0; i < (int)metrics.refresh_rate_count; ++i) {
			metrics.refresh_rates[i] = supported_refresh_rates[i];
		}

		*out_metrics = metrics;

		return true;
	} catch (std::exception const &e) {
		U_LOG_E("Could not get display metrics: %s", e.what());
		return false;
	}
}

bool
android_custom_surface_get_display_real_size(
    struct _JavaVM *vm, void *context, int32_t display_id, uint32_t *out_width, uint32_t *out_height)
{
	if (vm == nullptr || context == nullptr) {
		return false;
	}
	jni::init(vm);

	try {
		Context ctx((jobject)context);
		DisplayManager dm = DisplayManager(ctx.getSystemService(Context::DISPLAY_SERVICE()));
		Display display = dm.getDisplay(display_id);
		if (display.isNull()) {
			return false;
		}
		jni::Object size = jni::Class("android/graphics/Point").newInstance();
		display.object().call<void>("getRealSize(Landroid/graphics/Point;)V", size);
		const int w = size.get<int>("x");
		const int h = size.get<int>("y");
		if (w <= 0 || h <= 0) {
			return false;
		}
		*out_width = (uint32_t)w;
		*out_height = (uint32_t)h;
		return true;
	} catch (std::exception const &e) {
		U_LOG_E("Could not get the size of display %d: %s", (int)display_id, e.what());
		return false;
	}
}

bool
android_custom_surface_can_draw_overlays(struct _JavaVM *vm, void *context)
{
	jni::init(vm);
	return Settings::canDrawOverlays(Context{(jobject)context});
}

float
android_custom_surface_get_display_refresh_rate(struct _JavaVM *vm, void *context)
{
	jni::init(vm);
	try {
		auto clazz = loadClassFromRuntimeApk((jobject)context, MonadoView::getFullyQualifiedTypeName());
		if (clazz.isNull()) {
			U_LOG_E("Could not load class '%s' from package '%s'", MonadoView::getFullyQualifiedTypeName(),
			        XRT_ANDROID_PACKAGE);
			return 0;
		}

		// Teach the wrapper our class before we start to use it.
		MonadoView::staticInitClass((jclass)clazz.object().getHandle());

		return MonadoView::getDisplayRefreshRate(Context((jobject)context));
	} catch (std::exception const &e) {
		U_LOG_E("Could not get display refresh rate: %s", e.what());
		return 0;
	}
}
