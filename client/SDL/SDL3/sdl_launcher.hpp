/** Optional private protocol for the native macOS launcher. */
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <freerdp/freerdp.h>
#include <winpr/json.h>
#include "sdl_clip_transfer.hpp"
#include "sdl_monitor_selection.hpp"
#include "sdl_refresh.hpp"
#include "sdl_window_geometry.hpp"

class SdlContext;

/** Receives clipboard file commands from the launcher. Calls arrive on the bridge reader
 * thread and must not block or call back into the launcher's handler registration. */
class SdlClipboardTransferHandler
{
  public:
	virtual ~SdlClipboardTransferHandler() = default;
	virtual void receiveClipboardFiles(const std::string& requestId,
	                                   const std::string& destination, uint64_t offer) = 0;
	virtual void cancelClipboardFiles(const std::string& requestId) = 0;
	/* Keeps an offer readable until it is released and lists its files. */
	virtual void holdClipboardFiles(const std::string& holdId, uint64_t offer) = 0;
	virtual void releaseClipboardFiles(const std::string& holdId) = 0;
	/* Receives one regular file of a held offer. */
	virtual void receiveHeldClipboardFile(const std::string& requestId,
	                                      const std::string& destination,
	                                      const std::string& holdId, uint64_t entry) = 0;
	/* Receives several entries of a held offer, with their folders. */
	virtual void receiveHeldClipboardFiles(const std::string& requestId,
	                                       const std::string& destination,
	                                       const std::string& holdId,
	                                       const std::vector<uint64_t>& entries) = 0;
};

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
	// Clipboard file transfers (clipboard_transfer_v1), opted in by start.clipboardTransfers.
	bool clipboardTransfersEnabled() const { return _clipboardTransfers; }
	void setClipboardHandler(SdlClipboardTransferHandler* handler);
	// The remote clipboard's current file offer; offer 0 means it holds no files.
	bool sendClipboardFiles(uint64_t offer, const SdlClipFileList* list, bool inFinder);
	bool sendClipboardTransfer(const std::string& requestId, const SdlClipProgress& progress);
	// Progress of local files the server pastes. The ID is made up by the client.
	bool sendClipboardUpload(const std::string& uploadId, const SdlClipProgress& progress);
	// Answers clipboard_hold (clipboard_hold_v1): the held files, or why they cannot be held.
	static constexpr size_t clipboardListingPage = 256;
	bool sendClipboardListing(const std::string& holdId, const SdlClipFileList& list);
	bool sendClipboardListingFailure(const std::string& holdId, SdlClipFailure failure);
	// The hold ID of the remote files the launcher put on the macOS pasteboard, for any session.
	// Empty when it holds something else. SDL main thread only.
	static std::optional<std::string> pasteboardRemoteFiles();
	// Composing RDP thread only, after the completed BGRA frame's writes finish.
	bool captureThumbnail(const BYTE* bgra, UINT32 width, UINT32 height, UINT32 stride);
	static bool isAuthenticationError(UINT32 error);

  private:
	Json message(const char* type);
	bool sendClipboardProgress(const char* type, const std::string& requestId,
	                           const SdlClipProgress& progress);
	Json request(Json event, const char* responseType);
	bool send(Json event);
	// Keeps only the newest unsent event per key. Never refused because the queue is full.
	bool sendLatest(const std::string& key, Json event);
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
	std::deque<std::pair<std::string, std::string>> _latest; // by key, sent after _outbound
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
	std::atomic<bool> _clipboardTransfers{ false };
	std::mutex _clipboardMutex; // Guards _clipboardHandler and calls into it.
	SdlClipboardTransferHandler* _clipboardHandler = nullptr;
	std::atomic<uint32_t> _screenRefresh{ 0 };
	std::atomic<bool> _cancelled{ false }, _closing{ false }, _focus{ false };
	std::atomic<bool> _hadConnected{ false }, _terminal{ false };
	bool _credentialsRead = false;
	bool _writing = false;
	bool _started = false;
	UINT64 _nextRequest = 0;
	std::atomic<size_t> _retryCount{ 0 };
};
