// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Simulation 3D display builder.
 * @author David Fattal
 * @ingroup drv_sim_display
 */

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_config_build.h"
#include "xrt/xrt_config_drivers.h"

#include "util/u_misc.h"
#include "util/u_debug.h"
#include "util/u_builders.h"
#include "util/u_logging.h"
#include "util/u_system_helpers.h"

#include "target_builder_interface.h"
#include "target_builder_input_provider.h"
#include "target_builder_qwerty_input.h"
#include "target_input_arbiter.h"
#include "target_input_plugin_loader.h"
#include "target_plugin_loader.h"
#include "target_rig_composer.h"

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty/qwerty_device.h"
#endif

#include <assert.h>
#include <string.h>
#include <stdlib.h>


DEBUG_GET_ONCE_BOOL_OPTION(force_sim_display, "FORCE_SIM_DISPLAY", false)


/*
 *
 * Helper functions.
 *
 */

static const char *driver_list[] = {
    "sim_display",
};

/*
 *
 * Member functions.
 *
 */

static xrt_result_t
sim_display_estimate_system(struct xrt_builder *xb,
                            cJSON *config,
                            struct xrt_prober *xp,
                            struct xrt_builder_estimate *estimate)
{
	estimate->certain.head = true;

	if (debug_get_bool_option_force_sim_display()) {
		estimate->priority = -10; // Forced: override vendor drivers (leia is -15)
	} else {
		estimate->priority = -20; // Fallback: below vendor drivers, above qwerty (-25)
	}

	return XRT_SUCCESS;
}

/*!
 * The sim_display builder, plus the one thing it owns beyond its own memory:
 * the rig composer (#1380). The composer is NOT in `xsysd->xdevs` -- it is the
 * head device's pose source, not a role holder -- so nothing else would free
 * it. Hanging it off the builder is safe because the builder outlives the
 * system: `oxr_instance_destroy` tears down `xsysd` (and with it the head that
 * polls the composer) before `xrt_instance_destroy` reaches the prober's
 * builders.
 */
struct sim_display_builder
{
	struct u_builder base;

	//! The rig composer bound as the head's pose source, or NULL.
	struct xrt_device *rig_composer;
};

//! Does the active display plug-in implement `set_pose_source` (an appended slot)?
static bool
sim_display_plugin_has_pose_source(const struct xrt_plugin_iface *plugin)
{
	return plugin != NULL &&
	       plugin->struct_size >=
	           offsetof(struct xrt_plugin_iface, set_pose_source) + sizeof(plugin->set_pose_source) &&
	       plugin->set_pose_source != NULL;
}

static xrt_result_t
sim_display_open_system_impl(struct xrt_builder *xb,
                             cJSON *config,
                             struct xrt_prober *xp,
                             struct xrt_tracking_origin *origin,
                             struct xrt_system_devices *xsysd,
                             struct xrt_frame_context *xfctx,
                             struct u_builder_roles_helper *ubrh)
{
	/*
	 * Device creation routes exclusively through the plug-in iface
	 * (ADR-019 / #256 / #263). The runtime DLL no longer link-includes
	 * any drv_sim_display symbols — sim-display ships as a plug-in DLL
	 * (DisplayXR-SimDisplay.dll) discovered at xrCreateInstance time.
	 */
	struct xrt_device *head = NULL;
	const struct xrt_plugin_iface *plugin = target_plugin_get_active();
	if (plugin != NULL && plugin->create_device != NULL) {
		if (plugin->create_device(NULL, &head) != XRT_SUCCESS) {
			head = NULL;
		}
	}
	if (head == NULL) {
		U_LOG_E(
		    "sim_display builder: no display-processor plug-in created a device. Verify a DisplayProcessor "
		    "plug-in DLL is registered (HKLM\\Software\\DisplayXR\\DisplayProcessors\\* on Windows).");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	// Add to device list.
	xsysd->xdevs[xsysd->xdev_count++] = head;

	// Assign to role(s).
	ubrh->head = head;

	// Read the display plug-in's nominal panel + viewer geometry ONCE,
	// here, and publish it to the input-provider host iface before any
	// provider gets to create devices (#1380): a gesture solver may ask
	// for it from create_devices on, and the qwerty block below wants the
	// same two numbers. Failure is non-fatal — the cache simply stays
	// unpopulated and `get_display_geometry` keeps answering
	// XRT_ERROR_INPUT_HOST_GEOMETRY_NOT_READY.
	XRT_MAYBE_UNUSED float screen_height_m = 0.0f;
	XRT_MAYBE_UNUSED float nominal_z_m = 0.0f;
	if (plugin != NULL &&
	    plugin->struct_size >=
	        offsetof(struct xrt_plugin_iface, get_display_info) + sizeof(plugin->get_display_info) &&
	    plugin->get_display_info != NULL) {
		struct xrt_plugin_display_info pdi = {0};
		pdi.struct_size = (uint32_t)sizeof(pdi);
		if (plugin->get_display_info(target_plugin_get_active_instance(), head, &pdi)) {
			// The per-monitor registry places this plug-in's back-compat
			// display claim on its panel's monitor (multi-screen M0).
			target_plugin_note_active_panel(&pdi);

			screen_height_m = pdi.display_height_m;
			nominal_z_m = pdi.nominal_viewer_z_m;

			struct xrt_input_host_display_geometry geo = {0};
			geo.struct_size = (uint32_t)sizeof(geo);
			geo.display_width_m = pdi.display_width_m;
			geo.display_height_m = pdi.display_height_m;
			geo.nominal_viewer_x_m = pdi.nominal_viewer_x_m;
			geo.nominal_viewer_y_m = pdi.nominal_viewer_y_m;
			geo.nominal_viewer_z_m = pdi.nominal_viewer_z_m;
			target_input_plugin_set_display_geometry(&geo);
		}
	}

	// Input-provider plug-ins run BEFORE qwerty (ADR-034 arbitration):
	// a provider's left/right motion controllers take the hand roles IF
	// their hardware is actually present; qwerty below then fills the
	// roles left empty. The head-pose path (set_pose_source) is
	// untouched — providers never supply a head.
	t_builder_add_input_provider_devices(xsysd, ubrh, U_LOGGING_INFO);

	// Add qwerty keyboard/mouse input devices (controllers + HMD for pose).
	struct xrt_device *qwerty_hmd = NULL;
	t_builder_add_qwerty_input(xsysd, ubrh, U_LOGGING_INFO, &qwerty_hmd);

	// Both candidate pairs are now in the device list, so their indices
	// are final: install the dynamic role arbitration. From here the
	// left/right roles re-resolve against provider presence on every
	// xrSyncActions — per app start, and mid-session on plug/unplug.
	t_input_arbiter_install(xsysd);

	// The rig composer built for this system below, if any (ADR-034 Amendment 9).
	struct xrt_device *composer_this_system = NULL;

#ifdef XRT_BUILD_DRIVER_QWERTY
	// Configure qwerty HMD pose and delegate head's pose to qwerty for
	// WASD/mouse camera control. Vendor-agnostic via the plug-in iface
	// (issue #256) — historically this code called
	// `sim_display_hmd_set_pose_source(head, qwerty_hmd)` directly,
	// which downcasts `head` to a sim_display container struct. With
	// iface->create_device potentially returning a non-sim device
	// (e.g. Leia), the direct call corrupted the head's vtable
	// backing and broke shell rendering. Route through the iface
	// instead; the plug-in owns the vendor-private cast.
	if (qwerty_hmd != NULL) {
		struct qwerty_device *qd = qwerty_device(qwerty_hmd);
		qd->pose.position = (struct xrt_vec3){0, 1.6f, 0};
		qd->pose.orientation = (struct xrt_quat){0, 0, 0, 1};

		// Dims for the qwerty system: screen height + nominal viewer Z
		// drive the WASD camera scaling. Read once, above, alongside
		// the geometry published to input providers.
		if (screen_height_m > 0.0f) {
			qd->sys->screen_height_m = screen_height_m;
		}
		if (nominal_z_m > 0.0f) {
			qd->sys->nominal_viewer_z = nominal_z_m;
		}

		// Bind the head's external pose source. Iface-routed; the
		// plug-in owns the vendor-private cast.
		//
		// #1380: the source is the RIG COMPOSER, not the qwerty HMD
		// directly. While the rig (navigation) role sits on the qwerty
		// floor the composer is a pass-through and the head's pose is
		// byte-for-byte what it always was; when an input provider's
		// NAVIGATION device takes the role the composer owns alignment,
		// continuity, recenter and composition. The display plug-in and
		// sim_display are untouched -- this is the same one hook.
		//
		// ADR-034 Amendment 9: the composer is created even when the
		// display plug-in lacks the hook. It then drives no head pose
		// (hosted apps do not navigate on such a display, as before), but
		// it still answers the travelled rig, so an app that asks its own
		// view rig to follow navigation (XR_DXR_view_rig spec 6) follows
		// the fly camera and any navigating provider on that display too.
		struct sim_display_builder *sdb = (struct sim_display_builder *)xb;
		t_rig_composer_destroy(&sdb->rig_composer);
		sdb->rig_composer = t_rig_composer_create(qwerty_hmd, xsysd, head);
		composer_this_system = sdb->rig_composer;

		if (sim_display_plugin_has_pose_source(plugin)) {
			struct xrt_device *source = sdb->rig_composer != NULL ? sdb->rig_composer : qwerty_hmd;
			plugin->set_pose_source(target_plugin_get_active_instance(), head, source);
		} else if (sdb->rig_composer != NULL) {
			U_LOG_W(
			    "sim_display builder: the display plug-in has no set_pose_source hook - the rig composer "
			    "drives no head pose and serves only view rigs that follow navigation (ADR-034 "
			    "Amendment 9).");
		}
	}
#endif

	/*
	 * No qwerty (Android: no SDL, no fly camera) but a provider that
	 * NAVIGATES — the touch provider, #132. The rig composer is what turns a
	 * NAVIGATION device into the head's pose, and until now it was only ever
	 * created on the qwerty path above, so on Android a navigating provider
	 * held the rig role and nothing read it. Bind the composer here with no
	 * floor device: while the role sits on the floor it emits the head's own
	 * static pose (seeded from the head, see t_rig_composer_create), so a
	 * box whose provider never claims is byte-for-byte unchanged. Gated on a
	 * navigation device actually being present so every other Android box —
	 * no provider, or a vendor DP without the hook — keeps today's head
	 * pose path untouched. (ADR-034 Amendment 9: without the hook the
	 * composer is still created, unbound, for view rigs that follow
	 * navigation.)
	 */
	if (qwerty_hmd == NULL) {
		bool have_nav = false;
		for (uint32_t i = 0; i < xsysd->xdev_count; i++) {
			if (xsysd->xdevs[i] != NULL && xsysd->xdevs[i]->device_type == XRT_DEVICE_TYPE_NAVIGATION) {
				have_nav = true;
				break;
			}
		}
		if (have_nav) {
			struct sim_display_builder *sdb = (struct sim_display_builder *)xb;
			t_rig_composer_destroy(&sdb->rig_composer);
			sdb->rig_composer = t_rig_composer_create(NULL, xsysd, head);
			composer_this_system = sdb->rig_composer;
			// ADR-034 Amendment 9: created with or without the hook (see the
			// qwerty block above); bound as the head's pose source only with it.
			if (sdb->rig_composer != NULL && sim_display_plugin_has_pose_source(plugin)) {
				plugin->set_pose_source(target_plugin_get_active_instance(), head, sdb->rig_composer);
				U_LOG_W(
				    "sim_display builder: no fly camera on this platform — the rig composer is bound "
				    "for the navigating input provider (#132).");
			}
		}
	}

	// ADR-034 Amendment 9 (XR_DXR_view_rig spec 6): publish the travelled rig
	// for view rigs that follow navigation — only a composer built for THIS
	// system. NULL (no composer) = nothing to follow; the builder owns the
	// composer and outlives xsysd.
	xsysd->rig_travel = t_rig_composer_get_travel(composer_this_system);

	return XRT_SUCCESS;
}

static void
sim_display_destroy(struct xrt_builder *xb)
{
	struct sim_display_builder *sdb = (struct sim_display_builder *)xb;

	// The head device is already gone (see struct sim_display_builder), so
	// nothing polls the composer any more and there is no pose-source
	// binding left to clear.
	t_rig_composer_destroy(&sdb->rig_composer);

	free(xb);
}


/*
 *
 * 'Exported' functions.
 *
 */

struct xrt_builder *
t_builder_sim_display_create(void)
{
	struct sim_display_builder *sdb = U_TYPED_CALLOC(struct sim_display_builder);
	struct u_builder *ub = &sdb->base;

	// xrt_builder fields.
	ub->base.estimate_system = sim_display_estimate_system;
	ub->base.open_system = u_builder_open_system_static_roles;
	ub->base.destroy = sim_display_destroy;
	ub->base.identifier = "sim_display";
	ub->base.name = "Simulated 3D Display";
	ub->base.driver_identifiers = driver_list;
	ub->base.driver_identifier_count = ARRAY_SIZE(driver_list);
	ub->base.exclude_from_automatic_discovery = false; // Always available as fallback

	// u_builder fields.
	ub->open_system_static_roles = sim_display_open_system_impl;

	return &ub->base;
}
