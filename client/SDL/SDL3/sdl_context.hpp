/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client
 *
 * Copyright 2022 Armin Novak <armin.novak@thincast.com>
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
#include <freerdp/performance.h>

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>

#include <freerdp/freerdp.h>

#include <SDL3/SDL.h>

#include <sdl_common_utils.hpp>

#include "sdl_window.hpp"
#include "sdl_fullscreen_state.hpp"
#include "sdl_disp.hpp"
#include "sdl_monitor_scale.hpp"
#include "sdl_clip.hpp"
#include "sdl_input.hpp"
#include "sdl_rail.hpp"
#include "sdl_update_queue.hpp"

#include "dialogs/sdl_connection_dialog_wrapper.hpp"

class SdlContext
{
  public:
	enum CursorType
	{
		CURSOR_NULL,
		CURSOR_DEFAULT,
		CURSOR_IMAGE
	};

	explicit SdlContext(rdpContext* context);
	SdlContext(const SdlContext& other) = delete;
	SdlContext(SdlContext&& other) = delete;
	~SdlContext() = default;

	SdlContext& operator=(const SdlContext& other) = delete;
	SdlContext& operator=(SdlContext&& other) = delete;

	[[nodiscard]] bool redraw(bool suppress = false);
	/* SDL thread: repaint cached pixels and queue a coalesced server refresh. */
	void requestScreenRefresh(SdlRefreshMode mode = SdlRefreshMode::Server);
	void requestScreenRefreshModes(uint32_t modes);
	void serviceRefreshHover();
	[[nodiscard]] bool refreshMenuOpen() const;
	/* RDP thread: send queued refreshes using the current desktop dimensions. */
	[[nodiscard]] bool serviceScreenRefresh();

	void setConnected(bool val);
	[[nodiscard]] bool isConnected() const;
	/* Transport-dead, outcome unknown: set by the RDP thread around
	 * auto-reconnect attempts. While set, session windows show a dimmed
	 * "Reconnecting..." overlay instead of a silent frozen frame. */
	void setReconnecting(bool val);
	[[nodiscard]] bool isReconnecting() const;
	/* Present the stalled overlay (dim + animated dots) on all windows.
	 * Main thread only; needs no GDI — reuses each window's last frame. */
	[[nodiscard]] bool redrawStalled();
	[[nodiscard]] bool showTopBarOn(const SdlWindow& window) const;
	[[nodiscard]] SDL_FPoint topBarPointerForDraw() const;
	[[nodiscard]] static int stalledDots();
	[[nodiscard]] bool localCursorOverride() const;
	[[nodiscard]] bool setTopBarPointerOver(bool over);
	/* Best-effort full repaint from the last frame (clears the overlay).
	 * Harmless no-op when disconnected; the next server frame repaints. */
	[[nodiscard]] bool repaintAll();
	void cleanup();

	[[nodiscard]] bool resizeable() const;
	[[nodiscard]] bool toggleResizeable();
	[[nodiscard]] bool setResizeable(bool enable);

	/* Session fullscreen: the request in flight, otherwise whether every
	 * window actually is fullscreen (see sdl_fullscreen_state.hpp). */
	[[nodiscard]] bool fullscreen() const;
	/* Session-wide toggle; `origin` is the window it was invoked from. */
	[[nodiscard]] bool toggleFullscreen(SDL_WindowID origin = 0);
	/* Request every window to enter or leave fullscreen. Thread safe: off the
	 * SDL main thread the request is forwarded to it. */
	[[nodiscard]] bool setFullscreen(bool enter, bool forceOriginalDisplay = false);
	/* Main thread: apply a queued request to one window and record failures
	 * or an already settled state. */
	[[nodiscard]] bool applyFullscreen(SDL_WindowID id, bool enter, bool forceOriginalDisplay);
	[[nodiscard]] const SdlFullscreenState& fullscreenState() const;

	[[nodiscard]] bool setMinimized();

	[[nodiscard]] bool grabMouse() const;
	[[nodiscard]] bool toggleGrabMouse();
	[[nodiscard]] bool setGrabMouse(bool enter);

	[[nodiscard]] bool grabKeyboard() const;
	[[nodiscard]] bool toggleGrabKeyboard();
	[[nodiscard]] bool setGrabKeyboard(bool enter);

	[[nodiscard]] rdpContext* context() const;
	[[nodiscard]] rdpClientContext* common() const;

	[[nodiscard]] bool setCursor(CursorType type);
	[[nodiscard]] bool setCursor(const rdpPointer* cursor);
	[[nodiscard]] rdpPointer* cursor() const;
	[[nodiscard]] bool restoreCursor();

	void setMonitorIds(const std::vector<SDL_DisplayID>& ids);
	[[nodiscard]] const std::vector<SDL_DisplayID>& monitorIds() const;
	[[nodiscard]] int64_t monitorId(uint32_t index) const;

	[[nodiscard]] bool push(const std::vector<SDL_Rect>& rects);
	[[nodiscard]] std::vector<SDL_Rect> pop();

	/* UI-thread evaluation counters for the process-global queue record.
	 * Input scheduling claims (one snapshot per update, motion coalescing)
	 * become falsifiable instead of inferred from redraw walls. */
	void noteMotionsCoalesced(uint64_t count);
	void noteUpdateReceived();
	void noteUpdateActed();
	void flushQueueMetrics(bool force = false);

	void setHasCursor(bool val);
	[[nodiscard]] bool hasCursor() const;

	void setMetadata();

	[[nodiscard]] int start();
	[[nodiscard]] int join();
	[[nodiscard]] bool requestStop();
	[[nodiscard]] bool shallAbort(bool ignoreDialogs = false);

	[[nodiscard]] bool createWindows();
	void servicePerformance();
	[[nodiscard]] bool updateWindowList();
	[[nodiscard]] bool updateWindow(SDL_WindowID id);

	[[nodiscard]] bool drawToWindows(const std::vector<SDL_Rect>& rects = {}, bool remoteContent = false);
	[[nodiscard]] bool drawToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects = {}, bool remoteContent = false);
	[[nodiscard]] bool minimizeAllWindows();
	[[nodiscard]] int exitCode() const;
	[[nodiscard]] const std::string& exitDetail() const
	{
		return _exitDetail;
	}
	[[nodiscard]] SDL_PixelFormat pixelFormat() const;

	[[nodiscard]] const SdlWindow* getWindowForId(SDL_WindowID id) const;
	[[nodiscard]] SdlWindow* getWindowForId(SDL_WindowID id);
	[[nodiscard]] bool allWindowsHidden() const;
	[[nodiscard]] SdlWindow* getFirstWindow();

	[[nodiscard]] bool addDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool removeDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool detectDisplays();
	[[nodiscard]] bool refreshDisplayWindows();
	[[nodiscard]] bool setHotplugMonitorSelection(const std::vector<SDL_DisplayID>& ids,
	                                              const SdlMonitorScaleOverrides& scales);
	[[nodiscard]] rdpMonitor getDisplay(SDL_DisplayID id) const;
	/** The pixel rows the system keeps above fullscreen content on a display, measured when
	 * displays are detected. */
	[[nodiscard]] int fullscreenTopInset(SDL_DisplayID id) const;
	/** Replaces a measured inset. Tests use it, since only real notched displays have one. */
	void setFullscreenTopInset(SDL_DisplayID id, int pixels);
	/** Bounds of a display in window coordinates, measured when displays are detected. usable:
	 * only the part that the menu bar and the Dock leave free. */
	[[nodiscard]] SDL_Rect displayBounds(SDL_DisplayID id, bool usable) const;
	/** Pixels of a display per unit of its bounds, 0 if unknown. */
	[[nodiscard]] float pixelDensity(SDL_DisplayID id) const;
	/** The core data scale factors the session asked for, recorded before monitor detection
	 * first derives them from a display, so later detections start from them again. */
	[[nodiscard]] std::pair<UINT32, UINT32> sessionCoreScale();
	/** Records the session's factors again on the next detection. Tests use it. */
	void resetSessionCoreScale();
	[[nodiscard]] std::vector<SDL_DisplayID> getDisplayIds() const;
	[[nodiscard]] bool parseMonitorScaleOverrides(const char* value);
	[[nodiscard]] bool validateMonitorScaleOverrides() const;
	void applyMonitorScaleOverride(rdpMonitor& monitor) const;
	void applyPrimaryMonitor(std::vector<rdpMonitor>& monitors) const;

	[[nodiscard]] sdlDispContext& getDisplayChannelContext();
	[[nodiscard]] sdlInput& getInputChannelContext();
	[[nodiscard]] sdlClip& getClipboardChannelContext();
	[[nodiscard]] SdlRail& getRailChannelContext();

	[[nodiscard]] SdlConnectionDialogWrapper& getDialog();

	[[nodiscard]] wLog* getWLog();

	[[nodiscard]] bool moveMouseTo(const SDL_FPoint& pos);

	[[nodiscard]] SDL_FPoint screenToPixel(SDL_WindowID id, const SDL_FPoint& pos);
	/* Map window-relative logical coordinates to the normalized RDP desktop.
	 * During capture, resolve the window under the event position first so its
	 * renderer scale and monitor origin apply. Keep the event's window ID for
	 * input focus and capture ownership. */
	[[nodiscard]] bool screenToRdp(SDL_WindowID id, const SDL_FPoint& pos, SDL_FPoint& rpos);

	[[nodiscard]] SDL_FPoint pixelToScreen(SDL_WindowID id, const SDL_FPoint& pos);
	[[nodiscard]] SDL_FRect pixelToScreen(SDL_WindowID id, const SDL_FRect& pos,
	                                      bool round = false);

	[[nodiscard]] bool handleEvent(const SDL_Event& ev);

	[[nodiscard]] COMMAND_LINE_ARGUMENT_A* args();
	[[nodiscard]] size_t argsCount() const;

	[[nodiscard]] static int argumentHandler(const COMMAND_LINE_ARGUMENT_A* arg, void* custom);

	[[nodiscard]] CriticalSection& lock();

	[[nodiscard]] std::vector<rdpPointer*>& pointers();
	[[nodiscard]] bool contains(const rdpPointer* ptr) const;

	[[nodiscard]] bool credentialsRead() const;
	void setCredentialsRead();

  private:
	friend struct SdlScreenRefreshFixture; // Inject completed pixels in the rendering regression.
	[[nodiscard]] bool resizeToScale(SdlWindow* window);
	[[nodiscard]] bool useLocalScale() const;

	[[nodiscard]] static BOOL preConnect(freerdp* instance);
	[[nodiscard]] static BOOL postConnect(freerdp* instance);
	static void postDisconnect(freerdp* instance);
	static void postFinalDisconnect(freerdp* instance);
	[[nodiscard]] static BOOL getAccessToken(freerdp* instance, AccessTokenType tokenType,
	                                         char** token, size_t count, ...);
	[[nodiscard]] static BOOL desktopResize(rdpContext* context);
	[[nodiscard]] static BOOL playSound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound);
	[[nodiscard]] static BOOL beginPaint(rdpContext* context);
	[[nodiscard]] static BOOL endPaint(rdpContext* context);
	[[nodiscard]] static DWORD WINAPI rdpThreadRun(SdlContext* sdl);

	[[nodiscard]] bool eventToPixelCoordinates(SDL_WindowID id, SDL_Event& ev);

	[[nodiscard]] SDL_FPoint applyLocalScaling(const SDL_FPoint& val) const;
	void removeLocalScaling(float& x, float& y) const;

	[[nodiscard]] bool handleEvent(const SDL_WindowEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_DisplayEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseButtonEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseMotionEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseWheelEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_TouchFingerEvent& ev);
	[[nodiscard]] bool topBarAllowed() const;
	void reassignTopBar(SDL_WindowID id, bool replace = false);
	[[nodiscard]] SDL_WindowID primaryWindowId() const;
	void resetTopBarPointer();
	[[nodiscard]] bool observeFullscreen(SDL_WindowID id, bool fullscreen);
	[[nodiscard]] bool presentFullscreen(SDL_WindowID id, bool fullscreen,
	                                     const SdlFullscreenState::Observation& observed);
	[[nodiscard]] bool handleTopBarMotion(const SDL_MouseMotionEvent& ev);
	[[nodiscard]] bool handleTopBarButton(const SDL_MouseButtonEvent& ev);
	struct TopBarPointerCapture
	{
		bool active = false;
		bool local = false;
		SDL_WindowID windowId = 0;
		SdlTopBarButton button = SdlTopBarButton::None;
	};

	enum class TopBarGestureOwner
	{
		None,
		Local,
		Remote
	};

	[[nodiscard]] TopBarPointerCapture* topBarCapture(Uint8 button);
	[[nodiscard]] const TopBarPointerCapture* topBarCapture(Uint8 button) const;
	[[nodiscard]] bool hasTopBarCapture(bool local) const;
	[[nodiscard]] bool redrawWindows();
	bool performanceButton(const SDL_MouseButtonEvent& event);
	bool performanceMotion(const SDL_MouseMotionEvent& event);

	void updateDisplayOffsets();

	[[nodiscard]] bool createPrimary();
	[[nodiscard]] std::string windowTitle() const;
	[[nodiscard]] bool waitForWindowsCreated();

	void sdl_client_cleanup(int exit_code, const std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_connect(std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_run(std::string& error_msg);

	[[nodiscard]] int error_info_to_error(DWORD* pcode, char** msg, size_t* len) const;

	void applyMonitorOffset(SDL_WindowID window, float& x, float& y) const;

	void updateMonitorDataFromOffsets();

	rdpContext* _context = nullptr;
	wLog* _log = nullptr;

	std::atomic<bool> _connected = false;
	std::atomic<bool> _reconnecting = false;
	bool _cursor_visible = true;
	std::unique_ptr<rdpPointer, void (*)(rdpPointer*)> _cursor;
	CursorType _cursorType = CURSOR_NULL;
	std::vector<SDL_DisplayID> _monitorIds;
	SdlUpdateQueue _updates;
	/* Process-global UI evaluation counters, flushed as one queue record
	 * per second from the UI thread (drawToWindows / redrawStalled). */
	struct QueueAccum final
	{
		uint64_t pushes = 0;
		uint64_t attemptedRects = 0;
		uint64_t mergedRects = 0;
		uint64_t collapsedEvents = 0;
		uint64_t pops = 0;
		uint64_t emptyPops = 0;
		uint64_t popRects = 0;
		uint64_t queueWaitNs = 0;
		uint64_t updateReceived = 0;
		uint64_t updateActed = 0;
		uint64_t motionsCoalesced = 0;
		uint64_t yuvTiles = 0;
		uint64_t yuvWorkCreated = 0;
		uint64_t yuvWorkReused = 0;
		[[nodiscard]] bool active() const
		{
			return pushes != 0 || pops != 0 || updateReceived != 0 || motionsCoalesced != 0;
		}
	};
	QueueAccum _queueAccum;
    QueueAccum _performanceQueue;
    bool _performanceEnabled=false,_performanceOverlayVisible=false;
    unsigned _performanceAppliedMask=0;
    uint64_t _performanceAppliedGeneration=0;
    uint64_t _performanceLastNs=0,_performanceSequence=0;
    rdpPerformanceSnapshot _performancePrevious{};
    SDL_WindowID _performanceCapture=0;
    bool _performanceOrphanCapture=false;
	uint64_t _queueIntervalStartNs = 0;
	uint32_t _yuvLastTiles = 0;
	uint32_t _yuvLastCreated = 0;
	uint32_t _yuvLastReused = 0;
	/* SDL */
	bool _resizeable = false;
	bool _grabMouse = false;
	bool _grabKeyboard = false;

	/* RemoteApp pointer state */
	struct
	{
		SDL_WindowID window = 0;
		SDL_FPoint local = {};
		SDL_FPoint server = {};
	} _lastMotion; /* last motion forwarded to the server */
	struct
	{
		SDL_WindowID window = 0;
		Uint64 time = 0;
	} _lastRelease;
	int _exitCode = -1;
	std::string _exitDetail;
	std::atomic<bool> _rdpThreadRunning = false;
	/* Unlike the core abort event, this cannot be cleared by reconnect. */
	std::atomic<bool> _stopRequested = false;
	SDL_PixelFormat _sdlPixelFormat = SDL_PIXELFORMAT_UNKNOWN;

	CriticalSection _critical;

	using SDLSurfacePtr = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;

	SDLSurfacePtr _primary;
	SDL_FPoint _localScale{ 1.0f, 1.0f };

	sdlDispContext _disp;
	sdlInput _input;
	sdlClip _clip;
	SdlRail _rail;

	SdlConnectionDialogWrapper _dialog;

	std::map<SDL_DisplayID, rdpMonitor> _displays;
	std::map<SDL_DisplayID, int> _fullscreenTopInsets;
	std::optional<std::pair<UINT32, UINT32>> _sessionCoreScale;
	std::map<SDL_WindowID, SdlWindow> _windows;
	std::map<SDL_DisplayID, std::pair<SDL_Rect, SDL_Rect>> _offsets;
	std::map<SDL_DisplayID, SDL_Rect> _displayBounds;
	std::map<SDL_DisplayID, SDL_Rect> _usableBounds;
	SDL_DisplayID _primaryDisplay = 0;
	/* Actual per-window fullscreen state, the bar's window, pin and visibility. */
	SdlFullscreenState _fullscreenState;
	SDL_FPoint _topBarPointer{ -1.0f, -1.0f };
	SdlTopBarButton _topBarHoveredButton = SdlTopBarButton::None;
	/* Pointer is over the visible connection bar: show the local arrow there. */
	bool _topBarPointerOver = false;
	/* Floating-bar move/resize gesture (mstsc-style): press on the title area
	 * drags the bar, press on an edge handle resizes its width. */
	enum class TopBarDragMode
	{
		None,
		Move,
		Resize
	};
	TopBarDragMode _topBarDrag = TopBarDragMode::None;
	SDL_WindowID _topBarDragWindow = 0;
	SDL_FPoint _topBarDragGrab{};
	SdlTopBarRect _topBarDragRect{};
	bool _topBarDragLeftEdge = false;
	TopBarGestureOwner _topBarGestureOwner = TopBarGestureOwner::None;
	std::array<TopBarPointerCapture, SDL_BUTTON_X2 + 1> _topBarCaptures{};

	uint32_t _windowWidth = 0;
	uint32_t _windowHeight = 0;
	WinPREvent _windowsCreatedEvent;
	WinPREvent _screenRefreshEvent;
	std::atomic<uint32_t> _screenRefreshModes{0};
	std::mutex _screenOutputMutex;
	std::atomic<bool> _screenOutputSuppressed{false};
	bool _screenResumePending = false;
	unsigned _screenResumeRetries = 0;
	bool _refreshEscapeCaptured = false;
	std::thread _thread;
	std::vector<COMMAND_LINE_ARGUMENT_A> _args;
	std::optional<bool> _connectionDialog;
	std::vector<rdpPointer*> _valid_pointers;
	SdlMonitorScaleOverrides _monitorScaleOverrides;
	bool _monitorScaleOverridesConfigured = false;
	bool _credentialsRead = false;
};
