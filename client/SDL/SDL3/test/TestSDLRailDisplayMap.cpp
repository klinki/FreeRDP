/** RemoteApp window positions between server pixels and local points. */
#include "../sdl_rail_display_map.hpp"

#include <cstdio>

static bool expect(bool value, const char* message)
{
	if (!value)
		(void)fprintf(stderr, "%s\n", message);
	return value;
}

static bool at(const SDL_Point& p, int x, int y)
{
	if ((p.x == x) && (p.y == y))
		return true;
	(void)fprintf(stderr, "got %d,%d, expected %d,%d\n", p.x, p.y, x, y);
	return false;
}

/* A 2x display that is not the main one is the server's primary; a 1x display is above it. */
static SdlRailDisplayMap laptopAndExternal()
{
	return SdlRailDisplayMap({ { 2, { -1920, 1080, 1470, 956 }, { 0, 0, 2940, 1912 } },
	                           { 3, { -1920, 0, 1920, 1080 }, { 0, -1080, 1920, 1080 } } });
}

static bool on(const SdlRailDisplayMap::Display* display, SDL_DisplayID id)
{
	const SDL_DisplayID got = display ? display->id : 0;
	if (got == id)
		return true;
	(void)fprintf(stderr, "got display %u, expected %u\n", static_cast<unsigned>(got),
	              static_cast<unsigned>(id));
	return false;
}

static bool testEmpty()
{
	const SdlRailDisplayMap map;
	return expect(map.empty() && on(map.find({ 5, -7, 10, 10 }), 0) && on(map.at({ 5, 7 }), 0) &&
	                  on(map.primary(), 0),
	              "there may be no display");
}

static bool testFind()
{
	const auto map = laptopAndExternal();
	return expect(on(map.find({ 0, 0, 478, 430 }), 2) && on(map.find({ 200, -900, 478, 430 }), 3),
	              "a window is on the display that shows it") &&
	       expect(on(map.find({ 100, -100, 478, 430 }), 2) &&
	                  on(map.find({ 100, -300, 478, 430 }), 3),
	              "a window across two displays is on the one showing most of it") &&
	       expect(on(map.find({ 3000, 100, 100, 100 }), 2),
	              "a window outside all displays is on the nearest one") &&
	       expect(on(map.find({ 40, 60, 0, 0 }), 2), "an empty rectangle is treated as a point");
}

static bool testPointer()
{
	const auto map = laptopAndExternal();
	return expect(on(map.at({ -1000.5f, 1080.0f }), 2) && on(map.at({ -1000.5f, 1079.9f }), 3),
	              "the pointer is on the display under it") &&
	       expect(on(map.at({ -400.0f, 1500.0f }), 2), "outside it belongs to the nearest one");
}

static bool testConvert()
{
	const auto map = laptopAndExternal();
	const auto* laptop = map.display(2);
	const auto* external = map.display(3);
	if (!expect(laptop && external && !map.display(1), "displays are found by id"))
		return false;
	using Map = SdlRailDisplayMap;
	return expect(at(Map::toPoints(*laptop, { 0, 0 }), -1920, 1080) &&
	                  at(Map::toPoints(*laptop, { 200, 100 }), -1820, 1130),
	              "offsets on a 2x display are halved") &&
	       expect(at(Map::toPoints(*external, { 200, -900 }), -1720, 180),
	              "offsets on a 1x display are kept") &&
	       expect(at(Map::toPixels(*laptop, SDL_Point{ -1820, 1130 }), 200, 100) &&
	                  at(Map::toPixels(*external, SDL_Point{ -1720, 180 }), 200, -900),
	              "positions convert back") &&
	       expect((Map::density(*laptop) == 2.0f) && (Map::density(*external) == 1.0f),
	              "each display has its own density");
}

/* What the first version got wrong: a window dragged from the 2x display to the 1x one above. With
 * the density of the window's display the pointer ran past the top of the remote desktop. */
static bool testDragAcross()
{
	const auto map = laptopAndExternal();
	const SDL_FPoint pointer = { -1300.0f, 275.0f };
	const auto* under = map.at(pointer);
	if (!expect(on(under, 3), "the pointer is on the upper display"))
		return false;
	const auto server = SdlRailDisplayMap::toPixels(*under, pointer);
	if (!expect((server.x == 620.0f) && (server.y == -805.0f), "its server position is there too"))
		return false;
	/* The server moved the window to 24 pixels above the pointer: so does the local one. */
	const SDL_Point window = { 600, -829 };
	return expect(at(SdlRailDisplayMap::toPoints(*under, window), -1320, 251),
	              "the grabbed point stays under the pointer");
}

static bool testShows()
{
	const auto map = laptopAndExternal();
	const auto& laptop = *map.display(2);
	const auto& external = *map.display(3);
	const SDL_Rect across = { 100, -10, 400, 300 };
	return expect(SdlRailDisplayMap::shows(laptop, across) &&
	                  SdlRailDisplayMap::shows(external, across) &&
	                  !SdlRailDisplayMap::contains(laptop, across) &&
	                  !SdlRailDisplayMap::contains(external, across),
	              "a window across a border is shown by both and inside neither") &&
	       expect(!SdlRailDisplayMap::shows(external, { 100, 0, 400, 300 }) &&
	                  SdlRailDisplayMap::contains(laptop, { 0, 0, 2940, 1912 }),
	              "a window that only touches a border is on one display");
}

static bool testWorkArea()
{
	const auto map = laptopAndExternal();
	const auto* primary = map.primary();
	if (!expect(on(primary, 2), "the primary is the monitor at the server origin"))
		return false;
	/* 33 points of menu bar, 50 of Dock. */
	const auto area = SdlRailDisplayMap::areaToPixels(*primary, { -1920, 1113, 1470, 873 });
	return expect((area.x == 0) && (area.y == 66) && (area.w == 2940) && (area.h == 1746),
	              "the work area is in server pixels, relative to the primary");
}

static bool testInvalidDisplays()
{
	const SdlRailDisplayMap map({ { 1, { 0, 0, 0, 0 }, { 0, 0, 100, 100 } },
	                              { 2, { 0, 0, 100, 100 }, { 0, 0, 0, 100 } } });
	return expect(map.empty(), "displays without a size are ignored");
}

int main()
{
	const bool ok = testEmpty() && testFind() && testPointer() && testConvert() &&
	                testDragAcross() && testShows() && testWorkArea() && testInvalidDisplays();
	return ok ? 0 : 1;
}
