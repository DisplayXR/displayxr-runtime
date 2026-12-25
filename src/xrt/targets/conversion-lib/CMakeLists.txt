# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0

# libdisplayxr-conversion.so (ADR-053 P5): the conversion core, the providers
# (libdxrc<NNN>_<id>.so from the APK's lib dir) and the conversion link
# server of the runtime APK's `:conversion` process, behind
# ConversionService.kt. Loaded ONLY there: no other runtime process maps a
# provider (conversion-provider-discovery.md §3.6). Its name does not match
# libdxrp / libdxri / libdxrc, so no plug-in loader mistakes it for a plug-in.
add_library(displayxr-conversion MODULE conversion_android.c)

target_link_libraries(
	displayxr-conversion
	PRIVATE
		displayxr::conversion_link
		displayxr::conversion_runtime
		target_lists
		aux_util
		${ANDROID_LOG_LIBRARY}
	)
