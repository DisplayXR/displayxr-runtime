// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  #3152: swapchain bookkeeping survives a failed compositor call.
 *
 * The real oxr_swapchain.c and oxr_swapchain_vk.c over a scripted xrt_swapchain
 * that hands out its images round robin and fails on demand. The rule:
 *
 * - release: the image always goes back (it can be acquired again), but only a
 *   successful release makes it the released one, which is what xrEndFrame
 *   requires before it composites a swapchain;
 * - acquire: a failure leaves no image acquired, since the app got no index;
 * - wait: a failure leaves the image acquired, to be waited on again;
 * - a lost device is XR_ERROR_SESSION_LOST, flagged once.
 */

#include "catch_amalgamated.hpp"

// These guard themselves; wrapping them would wrap the D3D headers too.
#include "oxr_objects.h"
#include "oxr_logger.h"
#include "oxr_handle.h"

extern "C" {
#include "oxr_swapchain_common.h"
}

#include <memory>

namespace {

struct scripted_swapchain
{
	struct xrt_swapchain base; // First: cast from the xrt_swapchain pointer.
	uint32_t next;
	int releases;
	xrt_result_t wait_ret;
	xrt_result_t barrier_to_app_ret;
	xrt_result_t barrier_to_comp_ret;
	xrt_result_t release_ret;
};

static scripted_swapchain *
scripted(struct xrt_swapchain *xsc)
{
	return reinterpret_cast<scripted_swapchain *>(xsc);
}

static xrt_result_t
fake_acquire(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	*out_index = scripted(xsc)->next;
	scripted(xsc)->next = (scripted(xsc)->next + 1) % xsc->image_count;
	return XRT_SUCCESS;
}

static xrt_result_t
fake_wait(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	return scripted(xsc)->wait_ret;
}

static xrt_result_t
fake_barrier(struct xrt_swapchain *xsc, enum xrt_barrier_direction direction, uint32_t index)
{
	return direction == XRT_BARRIER_TO_APP ? scripted(xsc)->barrier_to_app_ret : scripted(xsc)->barrier_to_comp_ret;
}

static xrt_result_t
fake_release(struct xrt_swapchain *xsc, uint32_t index)
{
	scripted(xsc)->releases++;
	return scripted(xsc)->release_ret;
}

static void
fake_destroy(struct xrt_swapchain *xsc)
{
	delete scripted(xsc);
}

static xrt_result_t
fake_create(struct xrt_compositor *xc, const struct xrt_swapchain_create_info *info, struct xrt_swapchain **out_xsc)
{
	scripted_swapchain *s = new scripted_swapchain();
	s->base.image_count = (info->create & XRT_SWAPCHAIN_CREATE_STATIC_IMAGE) != 0 ? 1 : 3;
	s->base.acquire_image = fake_acquire;
	s->base.wait_image = fake_wait;
	s->base.barrier_image = fake_barrier;
	s->base.release_image = fake_release;
	s->base.destroy = fake_destroy;
	s->base.reference.count = 1;
	*out_xsc = &s->base;
	return XRT_SUCCESS;
}

static xrt_result_t
fake_create_lost(struct xrt_compositor *xc,
                 const struct xrt_swapchain_create_info *info,
                 struct xrt_swapchain **out_xsc)
{
	return XRT_ERROR_COMPOSITOR_DEVICE_LOST;
}

struct Fixture
{
	std::unique_ptr<struct oxr_instance> inst{new struct oxr_instance()};
	std::unique_ptr<struct oxr_system> sys{new struct oxr_system()};
	std::unique_ptr<struct oxr_session> sess{new struct oxr_session()};
	struct xrt_compositor xc = {};
	struct oxr_logger log = {};
	struct oxr_swapchain *sc = nullptr;
	XrSwapchainCreateInfo info = {XR_TYPE_SWAPCHAIN_CREATE_INFO};

	explicit Fixture(bool vulkan, bool is_static = false)
	{
		oxr_log_init(&log, "test");
		sys->inst = inst.get();
		sess->sys = sys.get();
		sess->compositor = &xc;
		REQUIRE(oxr_handle_init(
		            &log, &sess->handle, OXR_XR_DEBUG_SESSION,
		            [](struct oxr_logger *, struct oxr_handle_base *) { return XR_SUCCESS; },
		            nullptr) == XR_SUCCESS);
		xc.create_swapchain = fake_create;
		info.width = info.height = 16;
		info.faceCount = info.arraySize = info.mipCount = info.sampleCount = 1;
		info.createFlags = is_static ? XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT : 0;
		REQUIRE(create(vulkan) == XR_SUCCESS);
	}

	~Fixture()
	{
		// Destroys the swapchain with it.
		oxr_handle_destroy(&log, &sess->handle);
	}

	XrResult
	create(bool vulkan)
	{
#ifdef XR_USE_GRAPHICS_API_VULKAN
		if (vulkan) {
			return oxr_swapchain_vk_create(&log, sess.get(), &info, &sc);
		}
#endif
		return oxr_swapchain_common_create(&log, sess.get(), &info, &sc);
	}

	scripted_swapchain &
	xsc()
	{
		return *scripted(sc->swapchain);
	}

	XrResult
	acquire(uint32_t *out_index)
	{
		return sc->acquire_image(&log, sc, nullptr, out_index);
	}

	XrResult
	wait()
	{
		XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wi.timeout = XR_INFINITE_DURATION;
		return sc->wait_image(&log, sc, &wi);
	}

	XrResult
	release()
	{
		return sc->release_image(&log, sc, nullptr);
	}

	//! One whole good cycle; returns the index.
	uint32_t
	cycle()
	{
		uint32_t index = UINT32_MAX;
		REQUIRE(acquire(&index) == XR_SUCCESS);
		REQUIRE(wait() == XR_SUCCESS);
		REQUIRE(release() == XR_SUCCESS);
		REQUIRE(sc->released.yes);
		REQUIRE(sc->released.index == (int)index);
		return index;
	}

	//! Nothing is held: every image can be acquired.
	void
	require_nothing_held()
	{
		REQUIRE(sc->acquired.num == 0);
		REQUIRE(u_index_fifo_is_empty(&sc->acquired.fifo));
		REQUIRE_FALSE(sc->inflight.yes);
		for (uint32_t i = 0; i < sc->swapchain->image_count; i++) {
			REQUIRE(sc->images[i].state == OXR_IMAGE_STATE_READY);
		}
	}
};

#ifdef XR_USE_GRAPHICS_API_VULKAN
#define BOTH_KINDS GENERATE(false, true)
#else
#define BOTH_KINDS false
#endif

} // namespace


TEST_CASE("oxr_swapchain: a failed release gives the image back but not its content", "[oxr][swapchain]")
{
	const bool vulkan = BOTH_KINDS;
	const bool barrier_fails = GENERATE(false, true);
	CAPTURE(vulkan, barrier_fails);
	Fixture f(vulkan);
	const uint32_t good = f.cycle();

	f.xsc().barrier_to_comp_ret = barrier_fails ? XRT_ERROR_FAILED_TO_SUBMIT_VULKAN_COMMANDS : XRT_SUCCESS;
	f.xsc().release_ret = barrier_fails ? XRT_SUCCESS : XRT_ERROR_VULKAN;
	// The GL / D3D path transitions inside its wait too.
	const bool wait_ok = vulkan || !barrier_fails;

	uint32_t index = UINT32_MAX;
	REQUIRE(f.acquire(&index) == XR_SUCCESS);
	REQUIRE(index != good);
	REQUIRE((f.wait() == XR_SUCCESS) == wait_ok);
	const int releases = f.xsc().releases;
	REQUIRE(f.release() == XR_ERROR_RUNTIME_FAILURE);

	// The compositor got the image back even though the barrier failed.
	CHECK(f.xsc().releases == releases + 1);
	f.require_nothing_held();
	// The previous good image is still the one to composite.
	CHECK(f.sc->released.yes);
	CHECK(f.sc->released.index == (int)good);
	CHECK_FALSE(f.sess->has_lost);
}

TEST_CASE("oxr_swapchain: releases that keep failing never exhaust the images", "[oxr][swapchain]")
{
	const bool vulkan = BOTH_KINDS;
	CAPTURE(vulkan);
	Fixture f(vulkan);
	f.xsc().release_ret = XRT_ERROR_VULKAN;
	for (int i = 0; i < 10; i++) {
		uint32_t index = UINT32_MAX;
		REQUIRE(f.acquire(&index) == XR_SUCCESS);
		REQUIRE(f.wait() == XR_SUCCESS);
		REQUIRE(f.release() == XR_ERROR_RUNTIME_FAILURE);
		REQUIRE_FALSE(f.sc->released.yes);
	}
	f.require_nothing_held();

	// And it recovers as soon as the compositor does.
	f.xsc().release_ret = XRT_SUCCESS;
	f.cycle();
}

TEST_CASE("oxr_swapchain: a static swapchain can be filled again after a failed release", "[oxr][swapchain]")
{
	const bool vulkan = BOTH_KINDS;
	CAPTURE(vulkan);
	Fixture f(vulkan, true);
	uint32_t index = UINT32_MAX;
	f.xsc().release_ret = XRT_ERROR_VULKAN;
	REQUIRE(f.acquire(&index) == XR_SUCCESS);
	REQUIRE(f.wait() == XR_SUCCESS);
	REQUIRE(f.release() == XR_ERROR_RUNTIME_FAILURE);

	f.xsc().release_ret = XRT_SUCCESS;
	f.cycle();
	// Once it holds content the single-acquire rule applies as before.
	REQUIRE(f.acquire(&index) == XR_ERROR_CALL_ORDER_INVALID);
}

TEST_CASE("oxr_swapchain: a failed wait can be waited again", "[oxr][swapchain]")
{
	Fixture f(false);
	uint32_t index = UINT32_MAX;
	REQUIRE(f.acquire(&index) == XR_SUCCESS);
	f.xsc().wait_ret = XRT_ERROR_VULKAN;
	REQUIRE(f.wait() == XR_ERROR_RUNTIME_FAILURE);
	REQUIRE_FALSE(f.sc->inflight.yes);
	f.xsc().wait_ret = XRT_TIMEOUT;
	REQUIRE(f.wait() == XR_TIMEOUT_EXPIRED);
	f.xsc().wait_ret = XRT_SUCCESS;
	REQUIRE(f.wait() == XR_SUCCESS);
	REQUIRE(f.release() == XR_SUCCESS);
	f.require_nothing_held();
	REQUIRE(f.sc->released.index == (int)index);
}

#ifdef XR_USE_GRAPHICS_API_VULKAN
TEST_CASE("oxr_swapchain: a failed Vulkan acquire is rolled back", "[oxr][swapchain]")
{
	Fixture f(true);

	// One image is legitimately held, to show the fifo keeps it.
	uint32_t held = UINT32_MAX;
	REQUIRE(f.acquire(&held) == XR_SUCCESS);

	SECTION("the barrier fails")
	{
		f.xsc().barrier_to_app_ret = XRT_ERROR_FAILED_TO_SUBMIT_VULKAN_COMMANDS;
	}
	SECTION("the wait fails")
	{
		f.xsc().wait_ret = XRT_ERROR_VULKAN;
	}
	SECTION("the wait times out")
	{
		f.xsc().wait_ret = XRT_TIMEOUT;
	}

	for (int i = 0; i < 10; i++) {
		// The scripted ring would offer the held image; skip over it.
		if (f.xsc().next == held) {
			f.xsc().next = (held + 1) % f.sc->swapchain->image_count;
		}
		uint32_t index = 77;
		REQUIRE(f.acquire(&index) == XR_ERROR_RUNTIME_FAILURE);
		REQUIRE(index == 77);
		REQUIRE(f.sc->acquired.num == 1);
		REQUIRE(f.xsc().releases == i + 1);
	}

	f.xsc().barrier_to_app_ret = XRT_SUCCESS;
	f.xsc().wait_ret = XRT_SUCCESS;
	REQUIRE(f.wait() == XR_SUCCESS);
	REQUIRE(f.sc->inflight.index == (int)held);
	REQUIRE(f.release() == XR_SUCCESS);
	f.require_nothing_held();
}
#endif

TEST_CASE("oxr_swapchain: a lost device is a lost session, reported once", "[oxr][swapchain]")
{
	const bool vulkan = BOTH_KINDS;
	CAPTURE(vulkan);
	Fixture f(vulkan);
	uint32_t index = UINT32_MAX;
	REQUIRE(f.acquire(&index) == XR_SUCCESS);
	REQUIRE(f.wait() == XR_SUCCESS);
	f.xsc().barrier_to_comp_ret = XRT_ERROR_COMPOSITOR_DEVICE_LOST;
	REQUIRE(f.release() == XR_ERROR_SESSION_LOST);
	CHECK(f.sess->has_lost);
	CHECK(f.sess->runtime_loss_pending);
	f.require_nothing_held();
	CHECK_FALSE(f.sc->released.yes);

	// xrPollEvent consumes the pending event; a second failure must not re-arm it.
	f.sess->runtime_loss_pending = false;
	f.xc.create_swapchain = fake_create_lost;
	struct oxr_swapchain *first = f.sc;
	CHECK(f.create(vulkan) == XR_ERROR_SESSION_LOST);
	CHECK(f.sc == first);
	CHECK_FALSE(f.sess->runtime_loss_pending);
}
