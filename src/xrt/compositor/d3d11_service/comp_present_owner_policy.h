// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Is a client of the D3D11 service a weave PRESENT-OWNER? A pure
 *         function, so ctest can pin the rule without a device or a window.
 * @ingroup comp_d3d11_service
 *
 * A present-owner (XR_DXR_weave, the DisplayXR Browser) draws its own top-level
 * window. The service must never hide, minimise, move or enrol that window as
 * a workspace tile: it is the only thing that shows the client's pixels (#1323).
 *
 * The service learns it in two steps. The verified client class is known when
 * the compositor is created; the window is bound by a later call, 0.3 to 0.6 s
 * after the client has taken its slot. Asking only for the bound window left a
 * gap in which a browser looked like a composed client, and under a workspace
 * controller its window was hidden and never shown again (#3100).
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * @param declared      The service admitted the client in the present-owner class.
 * @param window_bound  The client has bound the window it weaves into. Counts by
 *                      itself, for a client whose class does not say it.
 */
static inline bool
comp_client_is_present_owner(bool declared, bool window_bound)
{
	return declared || window_bound;
}

#ifdef __cplusplus
}
#endif
