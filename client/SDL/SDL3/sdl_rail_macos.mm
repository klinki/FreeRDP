/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL3 Client RAIL: window placement on macOS
 *
 * Copyright 2026 FreeRDP contributors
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
#include "sdl_rail_macos.hpp"

#import <AppKit/AppKit.h>
#import <objc/runtime.h>

/* AppKit keeps the title bar of a window reachable: it moves a window that would cover the menu
 * bar, or that spans two displays, whenever it is shown or moved. The server owns the position of
 * a RemoteApp window, and such a window has no native title bar, so it must stay where it was
 * put. NSWindow offers constrainFrameRect:toScreen: for this. SDL owns the window class, so the
 * method is added to that class and acts only on windows marked here. */

using ConstrainFrame = NSRect (*)(id, SEL, NSRect, NSScreen*);

static ConstrainFrame s_constrainFrame = nullptr;
static char s_railWindow; /* key of the marker: the last requested frame */

static bool isOnAnyScreen(NSRect frame)
{
	for (NSScreen* screen in [NSScreen screens])
	{
		if (NSIntersectsRect([screen frame], frame))
			return true;
	}
	return false;
}

static NSRect constrainRailFrame(NSWindow* self, SEL cmd, NSRect frame, NSScreen* screen)
{
	NSValue* requested = objc_getAssociatedObject(self, &s_railWindow);
	if (!requested)
		return s_constrainFrame(self, cmd, frame, screen);

	/* Without a screen the frame is one that was asked for. A resize by the user counts too. */
	if (!screen || [self inLiveResize])
	{
		objc_setAssociatedObject(self, &s_railWindow, [NSValue valueWithRect:frame],
		                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		return frame;
	}

	/* With one it is AppKit's adjustment after a move, which may also bring back a size the
	 * window once had on that display. Keep the requested frame, unless its display is gone. */
	const NSRect wanted = [requested rectValue];
	if (isOnAnyScreen(wanted))
		return wanted;
	return s_constrainFrame(self, cmd, frame, screen);
}

static NSWindow* nativeWindow(SDL_Window* window)
{
	return (__bridge NSWindow*)SDL_GetPointerProperty(
	    SDL_GetWindowProperties(window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
}

bool sdl_rail_macos_place(SDL_Window* window, const SDL_Rect& bounds)
{
	NSWindow* native = window ? nativeWindow(window) : nil;
	NSScreen* first = [[NSScreen screens] firstObject];
	if (!native || !first || (bounds.w <= 0) || (bounds.h <= 0))
		return false;
	/* AppKit counts from the bottom of the first screen. */
	const CGFloat bottom = NSHeight([first frame]) - bounds.y - bounds.h;
	const NSRect frame =
	    [native frameRectForContentRect:NSMakeRect(bounds.x, bottom, bounds.w, bounds.h)];
	[native setFrame:frame display:NO];
	return true;
}

bool sdl_rail_macos_keep_position(SDL_Window* window)
{
	/* A popup follows its parent, so it has no position of its own to keep. */
	if (!window || ((SDL_GetWindowFlags(window) & (SDL_WINDOW_POPUP_MENU | SDL_WINDOW_TOOLTIP)) != 0))
		return false;

	NSWindow* native = nativeWindow(window);
	if (!native)
		return false;

	if (!s_constrainFrame)
	{
		const SEL selector = @selector(constrainFrameRect:toScreen:);
		Class type = [native class];
		Method method = class_getInstanceMethod(type, selector);
		const IMP inherited = method_getImplementation(method);
		if ((type == [NSWindow class]) ||
		    !class_addMethod(type, selector, reinterpret_cast<IMP>(constrainRailFrame),
		                     method_getTypeEncoding(method)))
			return false;
		s_constrainFrame = reinterpret_cast<ConstrainFrame>(inherited);
	}
	objc_setAssociatedObject(native, &s_railWindow, [NSValue valueWithRect:[native frame]],
	                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return true;
}
