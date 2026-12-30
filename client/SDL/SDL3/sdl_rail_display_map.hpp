/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client RAIL display map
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

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_video.h>

/**
 * Maps RemoteApp window positions between server pixels and local points.
 *
 * macOS places windows in points while the server uses pixels relative to its primary monitor.
 * The monitors sent to the server are the displays without menu bar and Dock, moved together, so
 * their layout is not a scaled copy of the point layout. One offset for the whole desktop is
 * therefore wrong: a position has to be converted with the display the window is on.
 */
class SdlRailDisplayMap
{
  public:
	struct Display
	{
		SDL_DisplayID id = 0;
		SDL_Rect points{}; /* local bounds */
		SDL_Rect pixels{}; /* the monitor sent to the server */
	};

	SdlRailDisplayMap() = default;
	explicit SdlRailDisplayMap(std::vector<Display> displays) : _displays(std::move(displays))
	{
		_displays.erase(std::remove_if(_displays.begin(), _displays.end(),
		                               [](const Display& d) {
			                               return (d.points.w <= 0) || (d.points.h <= 0) ||
			                                      (d.pixels.w <= 0) || (d.pixels.h <= 0);
		                               }),
		                _displays.end());
	}

	[[nodiscard]] bool empty() const
	{
		return _displays.empty();
	}

	/** The display showing most of this server rectangle, else the nearest one. */
	[[nodiscard]] const Display* find(const SDL_Rect& pixels) const
	{
		return best(pixels, &Display::pixels);
	}

	/** The display under a local point, else the nearest one. */
	[[nodiscard]] const Display* at(const SDL_FPoint& points) const
	{
		const SDL_Rect rect = { static_cast<int>(std::floor(points.x)),
			                    static_cast<int>(std::floor(points.y)), 1, 1 };
		return best(rect, &Display::points);
	}

	[[nodiscard]] const Display* display(SDL_DisplayID id) const
	{
		for (const auto& d : _displays)
		{
			if (d.id == id)
				return &d;
		}
		return nullptr;
	}

	/** The server's primary monitor; nullptr if its display is gone. */
	[[nodiscard]] const Display* primary() const
	{
		for (const auto& d : _displays)
		{
			if ((d.pixels.x == 0) && (d.pixels.y == 0))
				return &d;
		}
		return nullptr;
	}

	/** Whether the display's monitor shows a part of this server rectangle. */
	[[nodiscard]] static bool shows(const Display& d, const SDL_Rect& pixels)
	{
		return area(d.pixels, pixels) > 0;
	}

	[[nodiscard]] static bool contains(const Display& d, const SDL_Rect& pixels)
	{
		return (pixels.x >= d.pixels.x) && (pixels.y >= d.pixels.y) &&
		       (int64_t{ pixels.x } + pixels.w <= int64_t{ d.pixels.x } + d.pixels.w) &&
		       (int64_t{ pixels.y } + pixels.h <= int64_t{ d.pixels.y } + d.pixels.h);
	}

	/** Pixels per point. */
	[[nodiscard]] static float density(const Display& d)
	{
		return static_cast<float>(d.pixels.w) / static_cast<float>(d.points.w);
	}

	[[nodiscard]] static SDL_Point toPoints(const Display& d, const SDL_Point& pixels)
	{
		return { convert(pixels.x, d.pixels.x, d.pixels.w, d.points.x, d.points.w),
			     convert(pixels.y, d.pixels.y, d.pixels.h, d.points.y, d.points.h) };
	}

	[[nodiscard]] static SDL_Point toPixels(const Display& d, const SDL_Point& points)
	{
		return { convert(points.x, d.points.x, d.points.w, d.pixels.x, d.pixels.w),
			     convert(points.y, d.points.y, d.points.h, d.pixels.y, d.pixels.h) };
	}

	/** Exact position, for the pointer. */
	[[nodiscard]] static SDL_FPoint toPixels(const Display& d, const SDL_FPoint& points)
	{
		const float scale = density(d);
		return { static_cast<float>(d.pixels.x) +
			         (points.x - static_cast<float>(d.points.x)) * scale,
			     static_cast<float>(d.pixels.y) +
			         (points.y - static_cast<float>(d.points.y)) * scale };
	}

	/** Server rectangle of an area on a display, for example its usable bounds. */
	[[nodiscard]] static SDL_Rect areaToPixels(const Display& d, const SDL_Rect& points)
	{
		/* Convert the edges, not the size: adjacent areas stay adjacent. */
		const auto from = toPixels(d, SDL_Point{ points.x, points.y });
		const auto to = toPixels(d, SDL_Point{ points.x + points.w, points.y + points.h });
		return { from.x, from.y, to.x - from.x, to.y - from.y };
	}

  private:
	[[nodiscard]] static int convert(int value, int from, int fromLength, int to, int toLength)
	{
		const double factor = static_cast<double>(toLength) / fromLength;
		return to + static_cast<int>(std::lround((static_cast<double>(value) - from) * factor));
	}

	[[nodiscard]] static int64_t overlap(int a, int alen, int b, int blen)
	{
		const auto end = std::min(int64_t{ a } + alen, int64_t{ b } + blen);
		return std::max<int64_t>(0, end - std::max(a, b));
	}

	[[nodiscard]] static int64_t gap(int a, int alen, int b, int blen)
	{
		return std::max<int64_t>(
		    { 0, int64_t{ b } - a - alen, int64_t{ a } - b - blen });
	}

	[[nodiscard]] static int64_t area(const SDL_Rect& a, const SDL_Rect& b)
	{
		return overlap(a.x, a.w, b.x, b.w) * overlap(a.y, a.h, b.y, b.h);
	}

	[[nodiscard]] const Display* best(SDL_Rect rect, SDL_Rect Display::* bounds) const
	{
		rect.w = std::max(1, rect.w);
		rect.h = std::max(1, rect.h);
		const Display* found = nullptr;
		int64_t foundArea = -1;
		int64_t foundDistance = 0;
		for (const auto& d : _displays)
		{
			const SDL_Rect& b = d.*bounds;
			const auto shown = area(rect, b);
			const auto dx = gap(rect.x, rect.w, b.x, b.w);
			const auto dy = gap(rect.y, rect.h, b.y, b.h);
			const auto distance = dx * dx + dy * dy;
			if (!found || (shown > foundArea) ||
			    ((shown == foundArea) && (distance < foundDistance)))
			{
				found = &d;
				foundArea = shown;
				foundDistance = distance;
			}
		}
		return found;
	}

	std::vector<Display> _displays;
};
