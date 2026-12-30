/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 Monitor Handling
 *
 * Copyright 2011 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2017 David Fort <contact@hardening-consulting.com>
 * Copyright 2018 Kai Harms <kharms@rangee.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

#include <SDL3/SDL.h>

#include <winpr/assert.h>
#include <winpr/crt.h>

#include <freerdp/log.h>

#define TAG CLIENT_TAG("sdl")

#include "sdl_monitor.hpp"
#include "sdl_context.hpp"
#include "sdl_monitor_layout.hpp"
#include "sdl_rail_platform.hpp"

typedef struct
{
	RECTANGLE_16 area;
	RECTANGLE_16 workarea;
	BOOL primary;
} MONITOR_INFO;

typedef struct
{
	int nmonitors;
	RECTANGLE_16 area;
	RECTANGLE_16 workarea;
	MONITOR_INFO* monitors;
} VIRTUAL_SCREEN;

/* See MSDN Section on Multiple Display Monitors: http://msdn.microsoft.com/en-us/library/dd145071
 */

int sdl_list_monitors([[maybe_unused]] SdlContext* sdl)
{
	SDL_Init(SDL_INIT_VIDEO);

	int nmonitors = 0;
	auto ids = SDL_GetDisplays(&nmonitors);

	printf("listing %d monitors:\n", nmonitors);
	for (int i = 0; i < nmonitors; i++)
	{
		SDL_Rect rect = {};
		auto id = ids[i];
		const auto brc = SDL_GetDisplayBounds(id, &rect);
		const char* name = SDL_GetDisplayName(id);

		if (!brc)
			continue;
		printf("     %s [%u] [%s] %dx%d\t+%d+%d\n", (i == 0) ? "*" : " ", id, name, rect.w, rect.h,
		       rect.x, rect.y);
	}
	SDL_free(ids);
	SDL_Quit();
	return 0;
}

[[nodiscard]] static BOOL sdl_apply_mon_max_size(SdlContext* sdl, UINT32* pMaxWidth,
                                                 UINT32* pMaxHeight)
{
	int32_t left = 0;
	int32_t right = 0;
	int32_t top = 0;
	int32_t bottom = 0;

	WINPR_ASSERT(pMaxWidth);
	WINPR_ASSERT(pMaxHeight);

	auto settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	for (size_t x = 0; x < freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount); x++)
	{
		auto monitor = static_cast<const rdpMonitor*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));

		left = std::min(monitor->x, left);
		top = std::min(monitor->y, top);
		right = std::max(monitor->x + monitor->width, right);
		bottom = std::max(monitor->y + monitor->height, bottom);
	}

	const int32_t w = right - left;
	const int32_t h = bottom - top;

	*pMaxWidth = WINPR_ASSERTING_INT_CAST(uint32_t, w);
	*pMaxHeight = WINPR_ASSERTING_INT_CAST(uint32_t, h);
	return TRUE;
}

[[nodiscard]] static BOOL sdl_apply_max_size(SdlContext* sdl, UINT32* pMaxWidth, UINT32* pMaxHeight)
{
	WINPR_ASSERT(sdl);
	WINPR_ASSERT(pMaxWidth);
	WINPR_ASSERT(pMaxHeight);

	auto settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	*pMaxWidth = 0;
	*pMaxHeight = 0;

	for (size_t x = 0; x < freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount); x++)
	{
		auto monitor = static_cast<const rdpMonitor*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));

		if (freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode))
		{
			/* RAIL requires full display coverage for 1:1 coordinates. Work area insets
			 * are reported via SPI_SET_WORK_AREA instead of clipping session size.
			 * The monitor is in pixels; SDL_GetDisplayBounds() would be in points. */
			*pMaxWidth = WINPR_ASSERTING_INT_CAST(uint32_t, monitor->width);
			*pMaxHeight = WINPR_ASSERTING_INT_CAST(uint32_t, monitor->height);
		}
		else if (freerdp_settings_get_bool(settings, FreeRDP_Fullscreen))
		{
			*pMaxWidth = WINPR_ASSERTING_INT_CAST(uint32_t, monitor->width);
			*pMaxHeight = WINPR_ASSERTING_INT_CAST(uint32_t, monitor->height);
		}
		else if (freerdp_settings_get_bool(settings, FreeRDP_Workarea))
		{
			SDL_Rect rect = {};
			SDL_GetDisplayUsableBounds(monitor->orig_screen, &rect);
			*pMaxWidth = WINPR_ASSERTING_INT_CAST(uint32_t, rect.w);
			*pMaxHeight = WINPR_ASSERTING_INT_CAST(uint32_t, rect.h);
		}
		else if (freerdp_settings_get_uint32(settings, FreeRDP_PercentScreen) > 0)
		{
			SDL_Rect rect = {};
			SDL_GetDisplayUsableBounds(monitor->orig_screen, &rect);

			*pMaxWidth = WINPR_ASSERTING_INT_CAST(uint32_t, rect.w);
			*pMaxHeight = WINPR_ASSERTING_INT_CAST(uint32_t, rect.h);

			if (freerdp_settings_get_bool(settings, FreeRDP_PercentScreenUseWidth))
				*pMaxWidth = (WINPR_ASSERTING_INT_CAST(uint32_t, rect.w) *
				              freerdp_settings_get_uint32(settings, FreeRDP_PercentScreen)) /
				             100;

			if (freerdp_settings_get_bool(settings, FreeRDP_PercentScreenUseHeight))
				*pMaxHeight = (WINPR_ASSERTING_INT_CAST(uint32_t, rect.h) *
				               freerdp_settings_get_uint32(settings, FreeRDP_PercentScreen)) /
				              100;
		}
		else if (freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) &&
		         freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight))
		{
			*pMaxWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
			*pMaxHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		}
	}
	return TRUE;
}

/* Multimon windows always go fullscreen after connecting, as /f windows do. */
[[nodiscard]] static bool sdl_connects_fullscreen(const rdpSettings* settings)
{
	return (freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) ||
	        freerdp_settings_get_bool(settings, FreeRDP_UseMultimon)) &&
	       !freerdp_settings_get_bool(settings, FreeRDP_SpanMonitors) &&
	       !freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode);
}

/* Send the monitors at connect as the fullscreen windows will report them. Otherwise the first
 * layout after connect differs from the connect-time data, and Windows applies it in a second,
 * late display reconfiguration (sheltie-app/sheltie-macos#24). */
static void sdl_shape_fullscreen_monitors(SdlContext* sdl, std::vector<rdpMonitor>& monitors)
{
	std::vector<int> insets;
	insets.reserve(monitors.size());
	for (const auto& monitor : monitors)
		insets.push_back(sdl->fullscreenTopInset(monitor.orig_screen));
	if (!sdl_fullscreen_connect_monitors(monitors, insets))
		WLog_Print(sdl->getWLog(), WLOG_WARN,
		           "connect-time multimon layout has monitors that are not adjacent to another one");
	for (size_t x = 0; x < monitors.size(); x++)
		if (insets[x] > 0)
			WLog_Print(sdl->getWLog(), WLOG_DEBUG,
			           "Display %" PRIu32 " keeps %d rows above fullscreen content; connect-time "
			           "monitor is %" PRId32 ",%" PRId32 " %" PRId32 "x%" PRId32,
			           monitors[x].orig_screen, insets[x], monitors[x].x, monitors[x].y,
			           monitors[x].width, monitors[x].height);
}

/* RemoteApp windows maximize to their monitor and menus stay inside it. The work area could keep
 * them out of the menu bar and the Dock, but the server only takes one for the primary. Send the
 * usable areas as the monitors where the client places windows by display (SdlRailDisplayMap).
 *
 * Windows draws every window of the session at one scale. Give all monitors the density and scale
 * of the sharpest display, so that a window keeps its size when it moves to another one. */
static void sdl_shape_remote_app_monitors(SdlContext* sdl, std::vector<rdpMonitor>& monitors)
{
	const rdpMonitor* sharpest = nullptr;
	float density = 0.0f;
	for (const auto& monitor : monitors)
	{
		const auto own = sdl->pixelDensity(monitor.orig_screen);
		if (own > density)
		{
			density = own;
			sharpest = &monitor;
		}
	}
	if (!sharpest)
		return;
	const auto scale = sdl->getDisplay(sharpest->orig_screen).attributes;

	auto displays = monitors;
	const auto pixels = [density](int points)
	{ return static_cast<INT32>(std::lround(static_cast<double>(points) * density)); };
	for (size_t x = 0; x < monitors.size(); x++)
	{
		auto& monitor = monitors[x];
		const auto bounds = sdl->displayBounds(monitor.orig_screen, false);
		const auto usable = sdl->displayBounds(monitor.orig_screen, true);
		monitor.attributes.desktopScaleFactor = scale.desktopScaleFactor;
		monitor.attributes.deviceScaleFactor = scale.deviceScaleFactor;
		sdl->applyMonitorScaleOverride(monitor);
		monitor.x = pixels(bounds.x);
		monitor.y = pixels(bounds.y);
		displays[x] = monitor;
		displays[x].width = pixels(bounds.w) & ~1; /* the server wants an even width */
		displays[x].height = pixels(bounds.h);
		monitor.width = pixels(usable.w) & ~1;
		monitor.height = pixels(usable.h);
	}
	const bool usable = sdl_remote_app_monitors(monitors, displays);
	if (!usable)
	{
		WLog_Print(sdl->getWLog(), WLOG_WARN,
		           "the usable display areas make no valid monitor layout, sending whole displays");
		monitors = displays;
	}
	sdl->getRailChannelContext().setMonitorShape(density, usable);
}

[[nodiscard]] static BOOL sdl_apply_display_properties(SdlContext* sdl)
{
	WINPR_ASSERT(sdl);

	rdpSettings* settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	std::vector<rdpMonitor> monitors;
	if (!freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) &&
	    !freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
	{
		if (freerdp_settings_get_bool(settings, FreeRDP_Workarea))
		{
			if (sdl->monitorIds().empty())
				return FALSE;
			const auto id = sdl->monitorIds().front();
			auto monitor = sdl->getDisplay(id);
			sdl->applyMonitorScaleOverride(monitor);
			monitor.is_primary = true;
			monitor.x = 0;
			monitor.y = 0;
			monitors.emplace_back(monitor);
			return freerdp_settings_set_monitor_def_array_sorted(settings, monitors.data(),
			                                                     monitors.size());
		}
		return TRUE;
	}
	for (const auto& id : sdl->monitorIds())
	{
		auto monitor = sdl->getDisplay(id);
		sdl->applyMonitorScaleOverride(monitor);
		monitors.emplace_back(monitor);
	}
	if (sdl_connects_fullscreen(settings))
		sdl_shape_fullscreen_monitors(sdl, monitors);
	else if (freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode) &&
	         railPlatformCaps().positionsInPoints)
		sdl_shape_remote_app_monitors(sdl, monitors);
	sdl->applyPrimaryMonitor(monitors);
	return freerdp_settings_set_monitor_def_array_sorted(settings, monitors.data(),
	                                                     monitors.size());
}

[[nodiscard]] static BOOL sdl_detect_single_window(SdlContext* sdl, UINT32* pMaxWidth,
                                                   UINT32* pMaxHeight)
{
	WINPR_ASSERT(sdl);
	WINPR_ASSERT(pMaxWidth);
	WINPR_ASSERT(pMaxHeight);

	rdpSettings* settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	if ((!freerdp_settings_get_bool(settings, FreeRDP_UseMultimon) &&
	     !freerdp_settings_get_bool(settings, FreeRDP_SpanMonitors)) ||
	    (freerdp_settings_get_bool(settings, FreeRDP_Workarea) &&
	     !freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode)))
	{
		/* If no monitors were specified on the command-line then set the current monitor as active
		 */
		if (freerdp_settings_get_uint32(settings, FreeRDP_NumMonitorIds) == 0)
		{
			SDL_DisplayID id = 0;
			const auto& ids = sdl->monitorIds();
			if (!ids.empty())
			{
				id = ids.front();
			}
			sdl->setMonitorIds({ id });
		}

		if (!sdl_apply_display_properties(sdl))
			return FALSE;
		return sdl_apply_max_size(sdl, pMaxWidth, pMaxHeight);
	}
	return sdl_apply_mon_max_size(sdl, pMaxWidth, pMaxHeight);
}

/* With a single remote monitor, the client core data carries its scale factors. The fullscreen
 * window reports its display's scale in the first layout, so send that scale at connect already.
 * Only with dynamic resolution, which sends that layout, and only for a factor the session left at
 * the default 100: a factor set with /scale, /scale-desktop or /scale-device, or imported from an
 * .rdp file, is sent as asked. An .rdp value of 100 cannot be told from the default; without an
 * override flag the first layout replaces it with the display's scale after connect anyway.
 * Every detection starts again from the session's factors, so a factor derived on an earlier
 * attempt follows a display or scale change. */
[[nodiscard]] static BOOL sdl_apply_connect_scale(SdlContext* sdl)
{
	rdpSettings* settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	const auto session = sdl->sessionCoreScale();
	UINT32 desktop = session.first;
	UINT32 device = session.second;

	auto monitor = static_cast<const rdpMonitor*>(
	    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, 0));
	/* A RemoteApp session has no later layout update that carries the scale. Several monitors are
	 * sent with a scale each, but Windows draws the session at this one: use the primary's, which
	 * is the first definition. */
	const bool usesDisplay =
	    freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode) ||
	    (sdl_connects_fullscreen(settings) &&
	     freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate) &&
	     (freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) == 1));
	if (usesDisplay && monitor)
	{
		const auto mask = freerdp_settings_get_uint64(settings, FreeRDP_MonitorOverrideFlags);
		const auto wantDesktop = monitor->attributes.desktopScaleFactor;
		const auto wantDevice = monitor->attributes.deviceScaleFactor;
		if (((mask & FREERDP_MONITOR_OVERRIDE_DESKTOP_SCALE) == 0) && (desktop == 100) &&
		    (wantDesktop >= 100) && (wantDesktop <= 500))
			desktop = wantDesktop;
		if (((mask & FREERDP_MONITOR_OVERRIDE_DEVICE_SCALE) == 0) && (device == 100) &&
		    ((wantDevice == 100) || (wantDevice == 140) || (wantDevice == 180)))
			device = wantDevice;
	}

	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, desktop) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DeviceScaleFactor, device))
		return FALSE;
	WLog_Print(sdl->getWLog(), WLOG_DEBUG,
	           "Connect-time desktop scale %" PRIu32 "/%" PRIu32 " (session %" PRIu32 "/%" PRIu32
	           ")",
	           desktop, device, session.first, session.second);
	return TRUE;
}

BOOL sdl_detect_monitors(SdlContext* sdl, UINT32* pMaxWidth, UINT32* pMaxHeight)
{
	WINPR_ASSERT(sdl);
	WINPR_ASSERT(pMaxWidth);
	WINPR_ASSERT(pMaxHeight);

	rdpSettings* settings = sdl->context()->settings;
	WINPR_ASSERT(settings);

	const auto& ids = sdl->getDisplayIds();
	if (ids.empty())
	{
		WLog_ERR(TAG, "No displays available for monitor detection");
		return FALSE;
	}
	if (!sdl->validateMonitorScaleOverrides())
		return FALSE;

	auto nr = freerdp_settings_get_uint32(settings, FreeRDP_NumMonitorIds);
	/* Announce all monitors in RemoteApp mode so windows can maximize on secondary displays.
	 * Selected ones too, even if it is only one: without multimon the session gets a monitor
	 * without a display, so the windows would open on the wrong display. */
	if (freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode) &&
	    !freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
	{
		if (!freerdp_settings_set_bool(settings, FreeRDP_UseMultimon, TRUE))
			return FALSE;
	}
	if (nr == 0)
	{
		if (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
			sdl->setMonitorIds(ids);
		else
		{
			sdl->setMonitorIds({ ids.front() });
		}
	}
	else
	{
		/* There were more IDs supplied than there are monitors */
		if (nr > ids.size())
		{
			WLog_ERR(TAG,
			         "Found %" PRIu32 " monitor IDs, but only have %" PRIuz " monitors connected",
			         nr, ids.size());
			return FALSE;
		}

		if (!freerdp_settings_get_pointer(settings, FreeRDP_MonitorIds))
		{
			WLog_ERR(TAG, "Monitor selection count is set without monitor IDs");
			return FALSE;
		}

		std::vector<SDL_DisplayID> used;
		for (size_t x = 0; x < nr; x++)
		{
			auto cur = static_cast<const UINT32*>(
			    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorIds, x));
			WINPR_ASSERT(cur);

			SDL_DisplayID id = *cur;

			/* the ID is no valid monitor index */
			if (std::find(ids.begin(), ids.end(), id) == ids.end())
			{
				WLog_ERR(TAG, "Supplied monitor ID[%" PRIuz "]=%" PRIu32 " is invalid", x, id);
				return FALSE;
			}

			/* The ID is already taken */
			if (std::find(used.begin(), used.end(), id) != used.end())
			{
				WLog_ERR(TAG, "Duplicate monitor ID[%" PRIuz "]=%" PRIu32 " detected", x, id);
				return FALSE;
			}
			used.push_back(id);
		}
		sdl->setMonitorIds(used);
	}

	if (!sdl_apply_display_properties(sdl))
		return FALSE;

	/* NumMonitorIds describes the explicit MonitorIds settings array, not
	 * the automatically detected selection stored in SdlContext. Changing
	 * only its count makes the next PreConnect dereference a missing array
	 * when credentials are retried in the same client process. */

	if (!sdl_detect_single_window(sdl, pMaxWidth, pMaxHeight))
		return FALSE;
	return sdl_apply_connect_scale(sdl);
}
