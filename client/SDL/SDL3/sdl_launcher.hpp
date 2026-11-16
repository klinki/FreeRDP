/** Optional private protocol for the native macOS launcher. */
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <array>
#include "sdl_hosted_input.hpp"
#include <freerdp/freerdp.h>
#include <winpr/json.h>
#include "sdl_monitor_selection.hpp"
#include "sdl_refresh.hpp"
#include "sdl_window_geometry.hpp"

class SdlContext;

class SdlLauncher
{
  public:
	using Json = std::unique_ptr<WINPR_JSON, decltype(&WINPR_JSON_Delete)>;
	SdlLauncher(int fd, std::string sessionId, rdpContext* context);
	~SdlLauncher();
	SdlLauncher(const SdlLauncher&) = delete;
	SdlLauncher& operator=(const SdlLauncher&) = delete;
	static SdlLauncher* active();
	// Pure discovery: no context, transport, SDL, display, or configuration access.
	static Json capabilities();
	static bool useAccessoryActivationPolicy(); // macOS main thread, after SDL_Init.
	bool prepare(std::vector<std::string>& arguments, std::string& error);
	bool hasDisplaySelection() const
	{
		return !_displaySelections.empty();
	}
	bool refreshDisplaySelection(SdlContext& sdl); // SDL main thread only
	bool applyTlsSecretsFile(rdpSettings* settings, std::string& error) const;
	bool authenticate(char** username, char** password, char** domain, rdp_auth_reason reason,
	                  bool rejected = false);
	DWORD certificate(const char* host, UINT16 port, const char* commonName, const char* subject,
	                  const char* issuer, const char* fingerprint, const char* oldSubject,
	                  const char* oldIssuer, const char* oldFingerprint, DWORD flags);
	SSIZE_T retry(size_t current, const char* module = "connection");
	void state(const char* phase);
	void ended(int exitCode, const std::string& detail);
	void setupFailed(const std::string& detail);
	void cancel();
	bool cancelled() const;
	bool hadConnected() const;
	void serviceFocus(); // SDL main thread only
	// SDL_RestoreWindow also un-maximizes, so focus only restores minimized windows.
	static bool focusRestoresWindow(SDL_WindowFlags flags)
	{
		return (flags & SDL_WINDOW_MINIMIZED) != 0;
	}
	/** Hosted rendering: applies queued layouts, announces windows, notices a lost launcher. */
	/** primary: the window of the session's primary display (SdlContext::primaryWindowId). */
	void serviceHosted(uint32_t primary = 0); // SDL main thread only
	/** Hosted rendering: tells the launcher which cursor to show. kind is "default", "hidden" or
	 * "image" with BGRA pixels in straight alpha. SDL main thread only. */
	void hostedCursor(const char* kind, const BYTE* bgra = nullptr, UINT32 width = 0,
	                  UINT32 height = 0, UINT32 hotX = 0, UINT32 hotY = 0);
	/** Hosted rendering: the server moved the pointer; position in window pixels. */
	void hostedWarp(SDL_WindowID window, float x, float y); // SDL main thread only
	uint32_t takeScreenRefreshRequests() { const auto modes = _screenRefresh.exchange(0); return _connected && !_cancelled && !_terminal ? modes : 0; }
	bool takeScreenRefreshRequest() { return takeScreenRefreshRequests() != 0; }
	bool requestClose(); // SDL main thread: queues a decision; never waits.
	bool closeConfirmationEnabled() const;
	bool thumbnailsEnabled() const;
	bool reverseMouseWheel() const;
	bool windowGeometryEnabled() const { return _rememberWindowSize; }
	void configureWindowGeometry(SDL_Window* window); // SDL main thread only
	void observeWindowGeometry(SDL_Window* window, Uint32 event); // SDL main thread only
    uint64_t performanceGeneration() const {return _performanceGeneration.load();}
    unsigned performanceMask() const {return _performanceMask.load();}
    bool performanceAvailable() const {return _performanceAvailable.load();}
    Json performanceMessage(const char* type) {return message(type);}
    bool sendPerformance(Json event);
    void requestPerformanceOverlay(bool visible);
    void requestPerformanceDetails();
	// Composing RDP thread only, after the completed BGRA frame's writes finish.
	bool captureThumbnail(const BYTE* bgra, UINT32 width, UINT32 height, UINT32 stride);
	static bool isAuthenticationError(UINT32 error);

  private:
	struct HostedLayout
	{
		uint32_t window = 0;
		int width = 0; // points
		int height = 0;
		float scale = 1.0f;
		int fullscreen = -1; // -1: not stated
		int desktopScale = 0; // percent; 0: not stated
	};
	bool hostedOcclusion(WINPR_JSON* event);
	static void hostedRequest(SDL_WindowID window, const char* action); // SDL main thread only
	bool hostedLayout(WINPR_JSON* event);
	bool hostedInput(WINPR_JSON* event);
	bool hostedFocus(WINPR_JSON* event);
	void releaseHostedInput(); // SDL main thread only
	std::vector<SdlHostedInput::Message> _hostedInputs; // guarded by _mutex; pixels until drained
	std::string _hostedCursorKind;                      // SDL main thread only
	bool _hostedRelease = false;                        // guarded by _mutex
	bool _hostedFocused = false;                        // guarded by _mutex; focus was gained
	SdlHostedInput::State _hostedInput;                 // SDL main thread only
	std::vector<HostedLayout> _hostedLayouts;                   // guarded by _mutex
	/* Per window: width, height, scale in thousandths, SDL display id, primary. */
	std::map<uint32_t, std::array<int, 5>> _hostedAnnounced;    // SDL main thread only
	std::vector<std::pair<uint32_t, bool>> _hostedVisibility;   // guarded by _mutex
	Json message(const char* type);
	Json request(Json event, const char* responseType);
	bool send(Json event);
	void readLoop();
	void writeLoop();
	void thumbnailLoop();
	void yieldActivationToLauncher(); // SDL main thread, before a close request.
	void activateAccessorySession(); // SDL main thread, before raising its windows.
	bool receive(Json event);
	std::vector<std::pair<std::string, UINT32>> displays(WINPR_JSON* array);
	void terminal(const char* outcome, int code, const std::string& detail);
	int _fd;
	std::string _sessionId;
	std::string _tlsSecretsFile;
	std::vector<SdlMonitorSelection> _displaySelections;
	rdpContext* _context;
	std::mutex _mutex;
	std::condition_variable _condition;
	std::deque<std::string> _outbound;
	Json _performancePending{nullptr,WINPR_JSON_Delete};
	Json _windowGeometryPending{nullptr, WINPR_JSON_Delete};
	std::atomic<bool> _rememberWindowSize{false};
	SDL_Point _restoreWindowSize{}, _reportedWindowSize{};
	SDL_WindowID _geometryWindow = 0;
	SdlWindowGeometry _windowGeometry;
	std::atomic<unsigned> _performanceMask{0};
	std::atomic<uint64_t> _performanceGeneration{0};
	std::atomic<bool> _performanceAvailable{false};
	Json _start{ nullptr, WINPR_JSON_Delete };
	struct Pending
	{
		std::string type;
		Json response{ nullptr, WINPR_JSON_Delete };
	};
	std::map<std::string, Pending> _pending;
	struct Thumbnail
	{
		std::vector<BYTE> pixels;
		UINT32 width = 0, height = 0;
	};
	Thumbnail _thumbnail;
	std::string _thumbnailRequest, _closeRequest;
	UINT64 _thumbnailEpoch = 0;
	std::chrono::steady_clock::time_point _lastThumbnailFrame{}, _lastThumbnailRequest{};
	std::thread _reader, _writer, _thumbnailWorker;
	std::atomic<bool> _confirmSessionClose{ false }, _thumbnailEnabled{ false }, _connected{ false };
	std::atomic<bool> _reverseMouseWheel{ false };
	std::atomic<uint32_t> _screenRefresh{ 0 };
	std::atomic<bool> _cancelled{ false }, _closing{ false }, _focus{ false };
	std::atomic<bool> _hadConnected{ false }, _terminal{ false };
	bool _credentialsRead = false;
	bool _writing = false;
	bool _started = false;
	UINT64 _nextRequest = 0;
	std::atomic<size_t> _retryCount{ 0 };
};
