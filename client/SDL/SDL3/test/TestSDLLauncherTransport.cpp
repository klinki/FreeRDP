/** Actual private socket protocol regression tests; never contacts an RDP host. */
#include "../sdl_launcher.hpp"
#include <freerdp/error.h>
#include <freerdp/client.h>
#include <freerdp/crypto/crypto.h>
#include <chrono>
#include <thread>
#include <winpr/crt.h>
#include <future>
#include <mutex>
#include <vector>
#include <iostream>
#include <poll.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WITH_OPENSSL
#include <openssl/opensslv.h>
#endif

// The production implementation only posts a quit event; avoid initializing a UI in this test.
bool sdl_push_quit()
{
	return true;
}
namespace
{
	constexpr const char* session = "7A4499D4-6232-4775-9326-57961998CE02";
	void require(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message);
	}
	std::string getString(WINPR_JSON* json, const char* key)
	{
		auto value = WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(json, key));
		return value ? value : "";
	}
	struct Connection
	{
		int peer = -1;
		freerdp* rdp = freerdp_new();
		std::unique_ptr<SdlLauncher> bridge;
		std::string buffered;
		Connection()
		{
			require(rdp && freerdp_context_new(rdp), "Cannot allocate test RDP context");
			int sockets[2];
			require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair failed");
			peer = sockets[0];
			bridge = std::make_unique<SdlLauncher>(sockets[1], session, rdp->context);
		}
		~Connection()
		{
			bridge.reset();
			if (peer >= 0)
				close(peer);
			freerdp_context_free(rdp);
			freerdp_free(rdp);
		}
		SdlLauncher::Json next()
		{
			while (buffered.find('\n') == std::string::npos)
			{
				pollfd fd{ peer, POLLIN, 0 };
				require(poll(&fd, 1, 2000) > 0, "Protocol response timed out");
				char bytes[4096];
				const auto n = recv(peer, bytes, sizeof(bytes), 0);
				require(n > 0, "Socket closed before response");
				buffered.append(bytes, static_cast<size_t>(n));
			}
			const auto end = buffered.find('\n');
			SdlLauncher::Json result(WINPR_JSON_ParseWithLength(buffered.data(), end),
			                         WINPR_JSON_Delete);
			buffered.erase(0, end + 1);
			require(result != nullptr, "Invalid protocol output");
			require(getString(result.get(), "sessionId") == session, "Wrong output session ID");
			require(WINPR_JSON_GetNumberValue(
			            WINPR_JSON_GetObjectItemCaseSensitive(result.get(), "v")) == 1,
			        "Wrong output version");
			return result;
		}
		void write(const std::string& frame)
		{
			require(::send(peer, frame.data(), frame.size(), 0) ==
			            static_cast<ssize_t>(frame.size()),
			        "Cannot write test frame");
		}
		void command(const char* type, const std::string& fields = "")
		{
			write(std::string("{\"v\":1,\"type\":\"") + type + "\",\"sessionId\":\"" + session +
			      "\"" + fields + "}\n");
		}
	};
	// Every wait has a deadline, including reader/worker teardown with a silent parent.
	template <typename Predicate> void eventually(Predicate predicate, const char* message)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!predicate())
		{
			require(std::chrono::steady_clock::now() < deadline, message);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}
	void startOptions(Connection& c, bool confirm, bool thumbnails)
	{
		c.command("start", std::string(",\"arguments\":[],\"displaySelections\":[],\"confirmSessionClose\":") +
		                       (confirm ? "true" : "false") + ",\"thumbnailsEnabled\":" +
		                       (thumbnails ? "true" : "false"));
		// True options are observable atomics published by the receiver.
		if (confirm)
			eventually([&] { return c.bridge->closeConfirmationEnabled(); }, "Close option not applied");
		if (thumbnails)
			eventually([&] { return c.bridge->thumbnailsEnabled(); }, "Thumbnail option not applied");
	}
	void performanceOverlayStyles()
	{
		Connection c;
		c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"performanceSupported\":true");
		eventually([&] { return c.bridge->performanceAvailable(); }, "Performance option not applied");
		c.command("performance_control", ",\"performanceEnabled\":true,\"performanceOverlayVisible\":true,\"performanceGeneration\":1,\"performanceOverlayStyle\":\"quake\"");
		eventually([&] { return c.bridge->performanceMask() == 7 && c.bridge->performanceGeneration() == 1; }, "Quake style not applied");
		c.bridge->requestPerformanceOverlay(false);
		std::ignore = c.next();
		require(c.bridge->performanceMask() == 5, "Hiding lost the Quake style");
		c.bridge->requestPerformanceOverlay(true);
		std::ignore = c.next();
		require(c.bridge->performanceMask() == 7, "Showing lost the Quake style");
		c.command("performance_control", ",\"performanceEnabled\":true,\"performanceOverlayVisible\":true,\"performanceGeneration\":2,\"performanceOverlayStyle\":\"panel\"");
		eventually([&] { return c.bridge->performanceMask() == 3 && c.bridge->performanceGeneration() == 2; }, "Panel style not restored");
		c.command("performance_control", ",\"performanceEnabled\":true,\"performanceOverlayVisible\":false,\"performanceGeneration\":3");
		eventually([&] { return c.bridge->performanceMask() == 1 && c.bridge->performanceGeneration() == 3; }, "Older control defaults to Panel");
		for (const auto field : {"\"invalid\"", "true", "null"})
		{
			Connection invalid;
			invalid.command("start", ",\"arguments\":[],\"displaySelections\":[],\"performanceSupported\":true");
			eventually([&] { return invalid.bridge->performanceAvailable(); }, "Performance option not applied");
			invalid.command("performance_control", std::string(",\"performanceEnabled\":false,\"performanceOverlayVisible\":false,\"performanceOverlayStyle\":") + field);
			eventually([&] { return invalid.bridge->cancelled(); }, "Invalid style did not reject the control");
		}
	}
	void windowGeometryOptions()
	{
		Connection enabled;
		enabled.command("start", ",\"arguments\":[],\"displaySelections\":[],\"rememberWindowSize\":true,\"windowSize\":{\"width\":900,\"height\":650}");
		eventually([&] { return enabled.bridge->windowGeometryEnabled(); }, "Window geometry option not applied");
		Connection legacy;
		startOptions(legacy, true, false);
		require(!legacy.bridge->windowGeometryEnabled(), "Older launcher unexpectedly enabled geometry reporting");
		for (const auto fields : {
		         ",\"rememberWindowSize\":\"true\"",
		         ",\"rememberWindowSize\":true,\"windowSize\":{\"width\":0,\"height\":600}",
		         ",\"rememberWindowSize\":true,\"windowSize\":{\"width\":900.5,\"height\":600}",
		         ",\"rememberWindowSize\":true,\"windowSize\":{\"width\":900,\"height\":999999}",
		         ",\"windowSize\":{\"width\":900,\"height\":600}" })
		{
			Connection invalid;
			invalid.command("start", std::string(",\"arguments\":[],\"displaySelections\":[]") + fields);
			eventually([&] { return invalid.bridge->cancelled(); }, "Invalid window geometry was accepted");
		}
	}
	void windowGeometryReporting()
	{
		require(SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy") && SDL_Init(SDL_INIT_VIDEO), "Cannot initialize geometry fixture");
		{
			Connection c;
			c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"rememberWindowSize\":true,\"windowSize\":{\"width\":900,\"height\":650}");
			eventually([&] { return c.bridge->windowGeometryEnabled(); }, "Window geometry option not applied");
			std::ignore = freerdp_settings_set_uint32(c.rdp->context->settings, FreeRDP_DesktopWidth, 800);
			std::ignore = freerdp_settings_set_uint32(c.rdp->context->settings, FreeRDP_DesktopHeight, 600);
			std::ignore = freerdp_settings_set_bool(c.rdp->context->settings, FreeRDP_DynamicResolutionUpdate, FALSE);
			auto window = SDL_CreateWindow("geometry transport fixture", 640, 480, SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE);
			require(window != nullptr, "Cannot create geometry fixture window");
			c.bridge->configureWindowGeometry(window);
			require(SDL_ShowWindow(window) && SDL_SyncWindow(window), "Cannot show geometry fixture");
			c.bridge->state("connected"); std::ignore = c.next();
			c.bridge->observeWindowGeometry(window, SDL_EVENT_WINDOW_SHOWN);
			auto first = c.next();
			auto size = WINPR_JSON_GetObjectItemCaseSensitive(first.get(), "windowSize");
			require(getString(first.get(), "type") == "window_geometry" &&
			        WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(size, "width")) == 900,
			        "Restored normal geometry not reported");
			for (int width = 700; width <= 900; width++)
			{
				require(SDL_SetWindowSize(window, width, 600) && SDL_SyncWindow(window), "Cannot resize geometry fixture");
				c.bridge->observeWindowGeometry(window, SDL_EVENT_WINDOW_RESIZED);
			}
			require(freerdp_settings_get_uint32(c.rdp->context->settings, FreeRDP_DesktopWidth) == 800 &&
			        freerdp_settings_get_uint32(c.rdp->context->settings, FreeRDP_DesktopHeight) == 600,
			        "Local geometry changed fixed remote desktop dimensions");
			c.bridge->ended(0, "geometry fixture complete");
			int lastWidth = 0;
			for (;;)
			{
				auto event = c.next();
				if (getString(event.get(), "type") == "ended") break;
				size = WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "windowSize");
				lastWidth = static_cast<int>(WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(size, "width")));
			}
			require(lastWidth == 900, "Latest coalesced geometry was not delivered before terminal event");
			SDL_DestroyWindow(window);
		}
		SDL_Quit();
	}
    void screenRefresh()
    {
        Connection c;
        c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"performanceSupported\":true");
        eventually([&] { return c.bridge->performanceAvailable(); }, "Start not applied");
        unsigned generation = 0;
        const auto barrier = [&] {
            ++generation;
            c.command("performance_control", ",\"performanceEnabled\":false,\"performanceOverlayVisible\":false,\"performanceGeneration\":" + std::to_string(generation));
            eventually([&] { return c.bridge->performanceGeneration() == generation; }, "Reader barrier not applied");
        };
        c.command("refresh_screen"); barrier();
        require(!c.bridge->takeScreenRefreshRequest(), "Refresh accepted before connected");
        c.bridge->state("connected"); std::ignore = c.next();
        c.write("{\"v\":1,\"type\":\"refresh_screen\",\"sessionId\":\"stale\"}\n"); barrier();
        require(!c.bridge->takeScreenRefreshRequest(), "Stale session refresh accepted");
        c.command("refresh_screen"); c.command("refresh_screen"); barrier();
        require(c.bridge->takeScreenRefreshRequests() == sdlRefreshBit(SdlRefreshMode::Server) && !c.bridge->takeScreenRefreshRequests(), "Refresh requests did not coalesce");
        uint32_t expectedModes = 0;
        for (const auto mode : sdlRefreshModes) {
            c.command("refresh_screen", std::string(",\"refreshMode\":\"") + sdlRefreshName(mode) + "\"");
            expectedModes |= sdlRefreshBit(mode);
        }
        barrier();
        require(c.bridge->takeScreenRefreshRequests() == expectedModes, "Distinct refresh methods were lost");
        c.command("refresh_screen"); barrier();
        c.bridge->state("reconnecting"); std::ignore = c.next();
        require(!c.bridge->takeScreenRefreshRequest(), "Pending refresh survived reconnect");
        c.command("refresh_screen"); barrier();
        c.bridge->state("connected"); std::ignore = c.next();
        require(!c.bridge->takeScreenRefreshRequest(), "Reconnecting refresh replayed after recovery");
        c.command("refresh_screen"); barrier(); c.command("cancel");
        eventually([&] { return c.bridge->cancelled(); }, "Cancel not applied");
        require(!c.bridge->takeScreenRefreshRequest(), "Cancelled refresh was delivered");
        for (const auto value : {"\"unknown\"", "1", "null", "true"}) {
            Connection invalid;
            invalid.command("refresh_screen", std::string(",\"refreshMode\":") + value);
            eventually([&] { return invalid.bridge->cancelled(); }, "Invalid refresh mode was accepted");
        }
    }
	void closeConfirmation()
	{
		Connection c;
		startOptions(c, true, false);
		// A close request can interrupt authentication; it need not wait for connected.
		require(c.bridge->requestClose(), "Close confirmation was not queued");
		auto request = c.next();
		require(getString(request.get(), "type") == "close_request", "Missing close request");
		const auto first = getString(request.get(), "requestId");
		require(!first.empty() && !c.bridge->requestClose(), "Repeated close was not coalesced");
		c.command("close_response", ",\"requestId\":\"stale\",\"accepted\":true");
		c.command("close_response", ",\"requestId\":\"" + first + "\",\"accepted\":\"true\"");
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		require(!c.bridge->cancelled() && !c.bridge->requestClose(), "Stale/invalid close response applied");
		c.command("close_response", ",\"requestId\":\"" + first + "\",\"accepted\":false");
		eventually([&] { return c.bridge->requestClose(); }, "Rejecting close did not restore session");
		request = c.next();
		const auto second = getString(request.get(), "requestId");
		require(second != first && !c.bridge->cancelled(), "New close request reused a completed ID");
		c.command("close_response", ",\"requestId\":\"" + first + "\",\"accepted\":true");
		c.command("close_response", ",\"requestId\":\"" + second + "\",\"accepted\":true");
		eventually([&] { return c.bridge->cancelled(); }, "Confirming close did not cancel");
		c.bridge->ended(0, "Synthetic confirmed close");
		auto ended = c.next();
		require(getString(ended.get(), "outcome") == "cancelled", "Confirmed close misclassified");
	}
	void closeCancellationAndEOF()
	{
		{
			Connection c;
			require(!c.bridge->requestClose() && c.bridge->cancelled(), "Default close must remain immediate");
		}
		for (bool eof : { false, true })
		{
			Connection c;
			startOptions(c, true, true);
			require(c.bridge->requestClose(), "Missing pending close");
			std::ignore = c.next();
			c.bridge->state("connected");
			std::ignore = c.next();
			// No frame exists: the thumbnail worker is waiting as well.
			c.command("thumbnail_request", ",\"requestId\":\"pending\"");
			if (eof)
			{
				close(c.peer);
				c.peer = -1;
			}
			else
				c.command("cancel");
			eventually([&] { return c.bridge->cancelled(); }, "Cancel/EOF waited for close confirmation");
			const auto began = std::chrono::steady_clock::now();
			c.bridge.reset();
			require(std::chrono::steady_clock::now() - began < std::chrono::seconds(2),
			        "Pending close/thumbnail worker prevented bounded teardown");
		}
	}
	UINT32 bigEndian(const BYTE* value)
	{
		return (static_cast<UINT32>(value[0]) << 24) | (static_cast<UINT32>(value[1]) << 16) |
		       (static_cast<UINT32>(value[2]) << 8) | value[3];
	}
	std::vector<BYTE> syntheticFrame(UINT32 width, UINT32 height)
	{
		std::vector<BYTE> pixels(static_cast<size_t>(width) * height * 4);
		UINT32 noise = 123456789;
		for (auto& pixel : pixels)
		{
			noise ^= noise << 13;
			noise ^= noise >> 17;
			noise ^= noise << 5;
			pixel = static_cast<BYTE>(noise);
		}
		return pixels;
	}
	void thumbnailBoundsAndDisable()
	{
		Connection c;
		startOptions(c, false, true);
		c.bridge->state("connected");
		std::ignore = c.next();
		const auto pixels = syntheticFrame(800, 600);
		require(!c.bridge->captureThumbnail(nullptr, 800, 600, 3200) &&
		            !c.bridge->captureThumbnail(pixels.data(), 800, 600, 1) &&
		            !c.bridge->captureThumbnail(pixels.data(), 0, 600, 3200),
		        "Invalid thumbnail source accepted");
		require(c.bridge->captureThumbnail(pixels.data(), 800, 600, 3200), "Valid completed frame rejected");
		require(!c.bridge->captureThumbnail(pixels.data(), 800, 600, 3200), "Thumbnail frame rate unbounded");
		c.command("thumbnail_request", ",\"requestId\":\"frame-1\"");
		c.command("thumbnail_request", ",\"requestId\":\"flood-ignored\"");
		auto event = c.next();
		require(getString(event.get(), "type") == "thumbnail" &&
		            getString(event.get(), "requestId") == "frame-1", "Thumbnail request correlation lost");
		const auto encoded = getString(event.get(), "pngBase64");
		require(!encoded.empty() && encoded.size() <= 350000, "Unbounded thumbnail envelope");
		BYTE* decoded = nullptr;
		size_t size = 0;
		crypto_base64_decode(encoded.c_str(), encoded.size(), &decoded, &size);
		std::unique_ptr<BYTE, decltype(&free)> owned(decoded, free);
		const BYTE signature[] = { 137, 80, 78, 71, 13, 10, 26, 10 };
		require(decoded && size >= 24 && size <= 262144 && memcmp(decoded, signature, 8) == 0 &&
		            memcmp(decoded + 12, "IHDR", 4) == 0, "Invalid or oversized thumbnail PNG");
		const auto width = bigEndian(decoded + 16), height = bigEndian(decoded + 20);
		require(width > 0 && width <= 320 && height > 0 && height <= 200 &&
		            WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "width")) == width &&
		            WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "height")) == height,
		        "PNG and advertised dimensions differ");
		c.command("thumbnail_request", ",\"thumbnailsEnabled\":false");
		eventually([&] { return !c.bridge->thumbnailsEnabled(); }, "Disable capture command ignored");
		require(!c.bridge->captureThumbnail(pixels.data(), 800, 600, 3200), "Disabled capture retained frame");
		c.command("cancel");
		eventually([&] { return c.bridge->cancelled(); }, "Thumbnail cancel ignored");
		c.bridge->ended(0, "Synthetic thumbnail cancellation");
		event = c.next();
		require(getString(event.get(), "type") == "ended", "Flood produced a second thumbnail");
	}
	void thumbnailBackpressureTeardown()
	{
		Connection c;
		startOptions(c, false, true);
		c.bridge->state("connected");
		std::ignore = c.next();
		// Keep output larger than this socket buffer to exercise a stalled parent.
		int size = 1024;
		std::ignore = setsockopt(c.peer, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
		const auto pixels = syntheticFrame(320, 200);
		require(c.bridge->captureThumbnail(pixels.data(), 320, 200, 1280), "Backpressure frame rejected");
		c.command("thumbnail_request", ",\"requestId\":\"unread\"");
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		const auto began = std::chrono::steady_clock::now();
		c.bridge.reset();
		require(std::chrono::steady_clock::now() - began < std::chrono::seconds(2),
		        "Unread thumbnail prevented bounded writer/worker teardown");
	}

	void mouseWheelOptions()
	{
		for (const auto fields : { "", ",\"reverseMouseWheel\":false", ",\"reverseMouseWheel\":true" })
		{
			Connection c;
			c.command("start", std::string(",\"arguments\":[],\"displaySelections\":[]") + fields);
			std::vector<std::string> arguments;
			std::string error;
			require(c.bridge->prepare(arguments, error), "Valid wheel option rejected");
			require(c.bridge->reverseMouseWheel() == (strstr(fields, "true") != nullptr),
			        "Wrong per-session mouse wheel option");
			require(arguments.empty(), "Mouse wheel option leaked into ordinary arguments");
		}
		for (const auto fields : { ",\"reverseMouseWheel\":\"true\"", ",\"reverseMouseWheel\":1",
		                          ",\"reverseMouseWheel\":null" })
		{
			Connection c;
			c.command("start", std::string(",\"arguments\":[],\"displaySelections\":[]") + fields);
			eventually([&] { return c.bridge->cancelled(); }, "Malformed wheel option accepted");
			require(!c.bridge->reverseMouseWheel(), "Malformed wheel option changed scroll direction");
		}
	}
	struct RecordingClipboardHandler : SdlClipboardTransferHandler
	{
		std::mutex mutex;
		std::vector<std::string> received, cancelled;
		std::string destination;
		uint64_t offer = 0;
		void receiveClipboardFiles(const std::string& requestId, const std::string& path,
		                           uint64_t value) override
		{
			std::lock_guard lock(mutex);
			received.push_back(requestId);
			destination = path;
			offer = value;
		}
		void cancelClipboardFiles(const std::string& requestId) override
		{
			std::lock_guard lock(mutex);
			cancelled.push_back(requestId);
		}
		std::vector<std::string> events;
		void holdClipboardFiles(const std::string& holdId, uint64_t value) override
		{
			std::lock_guard lock(mutex);
			events.push_back("hold " + holdId + " " + std::to_string(value));
		}
		void releaseClipboardFiles(const std::string& holdId) override
		{
			std::lock_guard lock(mutex);
			events.push_back("release " + holdId);
		}
		void receiveHeldClipboardFile(const std::string& requestId, const std::string& path,
		                              const std::string& holdId, uint64_t entry) override
		{
			std::lock_guard lock(mutex);
			events.push_back("receive " + requestId + " " + path + " " + holdId + " " +
			                 std::to_string(entry));
		}
		void receiveHeldClipboardFiles(const std::string& requestId, const std::string& path,
		                               const std::string& holdId,
		                               const std::vector<uint64_t>& entries) override
		{
			std::lock_guard lock(mutex);
			std::string event = "select " + requestId + " " + path + " " + holdId;
			for (const auto entry : entries)
				event += " " + std::to_string(entry);
			events.push_back(event);
		}
	};
	double getNumber(WINPR_JSON* json, const char* key)
	{
		return WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(json, key));
	}
	void requireTransferFailure(Connection& c, const char* requestId, const char* failure)
	{
		const auto reply = c.next();
		require(getString(reply.get(), "type") == "clipboard_transfer", "Missing transfer reply");
		require(getString(reply.get(), "requestId") == requestId, "Wrong transfer request ID");
		const auto transfer = WINPR_JSON_GetObjectItemCaseSensitive(reply.get(), "clipboardTransfer");
		require(getString(transfer, "phase") == "failed", "Rejected transfer not failed");
		require(getString(transfer, "failure") == failure, "Wrong transfer failure");
	}
	void clipboardTransfers()
	{
		{
			// Without the opt-in nothing is announced, and requests fail without reaching
			// the clipboard.
			Connection c;
			RecordingClipboardHandler handler;
			c.bridge->setClipboardHandler(&handler);
			c.command("start", ",\"arguments\":[],\"displaySelections\":[]");
			c.bridge->state("connected");
			std::ignore = c.next();
			require(!c.bridge->clipboardTransfersEnabled(), "Clipboard transfers enabled by default");
			SdlClipFileList list;
			require(!c.bridge->sendClipboardFiles(1, &list, false), "Files announced without opt-in");
			require(!c.bridge->sendClipboardUpload("upload-1", {}), "Upload reported without opt-in");
			c.command("clipboard_receive", ",\"requestId\":\"r1\",\"clipboardDestination\":\"/tmp\","
			                               "\"clipboardOffer\":3");
			requireTransferFailure(c, "r1", "unavailable");
			require(handler.received.empty(), "Receive reached the clipboard without opt-in");
			c.bridge->setClipboardHandler(nullptr);
		}
		{
			Connection c;
			RecordingClipboardHandler handler;
			c.bridge->setClipboardHandler(&handler);
			c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"clipboardTransfers\":true");
			eventually([&] { return c.bridge->clipboardTransfersEnabled(); },
			           "Clipboard transfer option not applied");
			c.bridge->state("connected");
			std::ignore = c.next();

			// Malformed requests never end the session; an identifiable one gets a reply.
			c.command("clipboard_receive", ",\"requestId\":7");
			c.command("clipboard_receive");
			c.command("clipboard_cancel", ",\"requestId\":\"\"");
			c.command("clipboard_receive", ",\"requestId\":\"r2\",\"clipboardDestination\":\"/tmp\","
			                               "\"clipboardOffer\":1.5");
			requireTransferFailure(c, "r2", "unavailable");
			c.command("clipboard_receive", ",\"requestId\":\"r3\",\"clipboardDestination\":\"/tmp\","
			                               "\"clipboardOffer\":42");
			eventually(
			    [&]
			    {
				    std::lock_guard lock(handler.mutex);
				    return handler.received.size() == 1;
			    },
			    "Receive request not forwarded");
			require(handler.received.front() == "r3" && handler.destination == "/tmp" &&
			            handler.offer == 42,
			        "Wrong forwarded receive request");
			c.command("clipboard_cancel", ",\"requestId\":\"r3\"");
			eventually(
			    [&]
			    {
				    std::lock_guard lock(handler.mutex);
				    return handler.cancelled.size() == 1;
			    },
			    "Cancel not forwarded");
			require(!c.bridge->cancelled(), "Clipboard commands ended the session");

			SdlClipFileList list;
			list.topLevelCount = 2;
			list.fileCount = 3;
			list.totalBytes = 1234;
			require(c.bridge->sendClipboardFiles(9, &list, false), "Offer not sent");
			auto files = c.next();
			require(getString(files.get(), "type") == "clipboard_files" &&
			            getNumber(files.get(), "clipboardOffer") == 9 &&
			            getNumber(files.get(), "clipboardItems") == 2 &&
			            getNumber(files.get(), "fileCount") == 3 &&
			            getNumber(files.get(), "totalBytes") == 1234 &&
			            WINPR_JSON_IsFalse(
			                WINPR_JSON_GetObjectItemCaseSensitive(files.get(), "clipboardInFinder")),
			        "Wrong file offer event");
			require(c.bridge->sendClipboardFiles(9, nullptr, false), "Withdrawal not sent");
			files = c.next();
			require(getNumber(files.get(), "clipboardOffer") == 0 &&
			            !WINPR_JSON_GetObjectItemCaseSensitive(files.get(), "fileCount"),
			        "Wrong withdrawal event");

			SdlClipProgress progress;
			progress.sequence = 4;
			progress.phase = SdlClipPhase::Copying;
			progress.completedBytes = 10;
			progress.totalBytes = 20;
			progress.fileIndex = 1;
			progress.fileCount = 2;
			progress.fileName = "a.txt";
			require(c.bridge->sendClipboardTransfer("r3", progress), "Progress not sent");
			auto event = c.next();
			auto transfer = WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardTransfer");
			require(getString(event.get(), "requestId") == "r3" &&
			            getNumber(transfer, "sequence") == 4 &&
			            getString(transfer, "phase") == "copying" &&
			            getNumber(transfer, "completedBytes") == 10 &&
			            getNumber(transfer, "totalBytes") == 20 &&
			            getNumber(transfer, "fileIndex") == 1 &&
			            getNumber(transfer, "fileCount") == 2 &&
			            getString(transfer, "fileName") == "a.txt" &&
			            !WINPR_JSON_GetObjectItemCaseSensitive(transfer, "failure"),
			        "Wrong progress event");
			require(c.bridge->sendClipboardUpload("upload-1", progress), "Upload not sent");
			event = c.next();
			transfer = WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardTransfer");
			require(getString(event.get(), "type") == "clipboard_upload" &&
			            getString(event.get(), "requestId") == "upload-1" &&
			            getNumber(transfer, "completedBytes") == 10,
			        "Wrong upload event");
			SdlClipProgress refused;
			refused.sequence = 1;
			refused.phase = SdlClipPhase::Failed;
			refused.failure = SdlClipFailure::InvalidName;
			refused.fileName = "a\\b";
			require(c.bridge->sendClipboardUpload("upload-2", refused), "Refusal not sent");
			event = c.next();
			transfer = WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardTransfer");
			require(getString(transfer, "phase") == "failed" &&
			            getString(transfer, "failure") == "invalidName" &&
			            getString(transfer, "fileName") == "a\\b",
			        "Wrong refusal event");
			progress.sequence = 5;
			progress.phase = SdlClipPhase::Failed;
			progress.failure = SdlClipFailure::TimedOut;
			require(c.bridge->sendClipboardTransfer("r3", progress), "Failure not sent");
			event = c.next();
			transfer = WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardTransfer");
			require(getString(transfer, "phase") == "failed" &&
			            getString(transfer, "failure") == "timedOut",
			        "Wrong failure event");
			c.bridge->setClipboardHandler(nullptr);
		}
	}
	void clipboardProgressBacklog()
	{
		// A launcher that does not read for a while still learns how every transfer ended.
		Connection c;
		c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"clipboardTransfers\":true");
		eventually([&] { return c.bridge->clipboardTransfersEnabled(); },
		           "Clipboard transfer option not applied");
		const std::string longName(200, 'x');
		constexpr uint64_t updates = 5000; // more than the socket and the queue hold
		SdlClipProgress progress;
		progress.fileName = longName;
		progress.fileIndex = 1;
		progress.fileCount = 1;
		for (progress.sequence = 1; progress.sequence < updates; progress.sequence++)
		{
			progress.phase = SdlClipPhase::Copying;
			require(c.bridge->sendClipboardTransfer("r1", progress), "Progress refused");
			require(c.bridge->sendClipboardUpload("upload-1", progress), "Upload refused");
		}
		progress.phase = SdlClipPhase::Finished;
		require(c.bridge->sendClipboardTransfer("r1", progress), "End refused");
		require(c.bridge->sendClipboardUpload("upload-1", progress), "End of upload refused");
		SdlClipFileList list;
		require(c.bridge->sendClipboardFiles(9, &list, false), "Queue full of progress");
		c.bridge->ended(0, "backlog fixture complete");
		std::map<std::string, uint64_t> last;
		std::map<std::string, std::string> phase;
		size_t received = 0;
		for (;;)
		{
			const auto event = c.next();
			if (getString(event.get(), "type") == "ended")
				break;
			if (getString(event.get(), "type") == "clipboard_files")
				continue;
			const auto id = getString(event.get(), "requestId");
			const auto transfer =
			    WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardTransfer");
			const auto sequence = static_cast<uint64_t>(getNumber(transfer, "sequence"));
			require(sequence > last[id], "Progress out of order");
			last[id] = sequence;
			phase[id] = getString(transfer, "phase");
			received++;
		}
		require(phase["r1"] == "finished" && phase["upload-1"] == "finished",
		        "The end of a transfer was lost");
		require(received < 2 * updates, "The fixture never built a backlog");
	}
	void clipboardListingBacklog()
	{
		Connection c;
		c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"clipboardTransfers\":true");
		eventually([&] { return c.bridge->clipboardTransfersEnabled(); },
		           "Clipboard transfer option not applied");
		const std::string detail(1000, 'x');
		for (size_t x = 0; x < 2000; x++) // fills the socket and the queue
			c.bridge->state(detail.c_str());

		SdlClipFileList list;
		for (size_t x = 0; x < 4096; x++)
		{
			SdlClipFile file;
			file.path = std::to_string(x);
			file.size = x;
			list.files.push_back(file);
		}
		list.topLevelCount = list.fileCount = list.files.size();
		require(c.bridge->sendClipboardFiles(9, &list, false), "Offer refused");
		require(c.bridge->sendClipboardListing("h1", list), "Listing refused");
		require(c.bridge->sendClipboardListingFailure("h2", SdlClipFailure::Busy),
		        "Listing failure refused");
		require(c.bridge->sendClipboardFiles(0, nullptr, false), "Withdrawal refused");

		size_t states = 0;
		size_t entries = 0;
		std::string failure;
		double offer = -1;
		while (entries < list.files.size() || failure.empty() || offer != 0)
		{
			const auto event = c.next();
			const auto type = getString(event.get(), "type");
			if (type == "state")
				states++;
			else if (type == "clipboard_files")
				offer = getNumber(event.get(), "clipboardOffer");
			else if (getString(event.get(), "requestId") == "h2")
				failure = getString(event.get(), "clipboardFailure");
			else
			{
				require(type == "clipboard_listing" &&
				            getNumber(event.get(), "clipboardEntryOffset") == entries,
				        "Listing out of order");
				entries += WINPR_JSON_GetArraySize(
				    WINPR_JSON_GetObjectItemCaseSensitive(event.get(), "clipboardEntries"));
			}
		}
		require(states < 2000, "The fixture never built a backlog");
	}
	void clipboardHolds()
	{
		{
			// Without the opt-in a hold is refused.
			Connection c;
			RecordingClipboardHandler handler;
			c.bridge->setClipboardHandler(&handler);
			c.command("start", ",\"arguments\":[],\"displaySelections\":[]");
			c.bridge->state("connected");
			std::ignore = c.next();
			c.command("clipboard_hold", ",\"requestId\":\"h0\",\"clipboardOffer\":3");
			const auto reply = c.next();
			require(getString(reply.get(), "type") == "clipboard_listing" &&
			            getString(reply.get(), "requestId") == "h0" &&
			            getString(reply.get(), "clipboardFailure") == "unavailable",
			        "Hold accepted without opt-in");
			require(handler.events.empty(), "Hold reached the clipboard without opt-in");
			c.bridge->setClipboardHandler(nullptr);
		}
		Connection c;
		RecordingClipboardHandler handler;
		c.bridge->setClipboardHandler(&handler);
		c.command("start", ",\"arguments\":[],\"displaySelections\":[],\"clipboardTransfers\":true");
		eventually([&] { return c.bridge->clipboardTransfersEnabled(); },
		           "Clipboard transfer option not applied");
		c.bridge->state("connected");
		std::ignore = c.next();

		c.command("clipboard_hold", ",\"requestId\":\"h1\",\"clipboardOffer\":0");
		auto reply = c.next();
		require(getString(reply.get(), "clipboardFailure") == "unavailable", "Invalid offer held");
		const std::string receive = ",\"clipboardDestination\":\"/tmp\",\"clipboardHold\":";
		c.command("clipboard_receive", ",\"requestId\":\"r1\"" + receive + "\"h1\"");
		requireTransferFailure(c, "r1", "unavailable");
		c.command("clipboard_receive",
		          ",\"requestId\":\"r2\"" + receive + "\"h1\",\"clipboardEntry\":-1");
		requireTransferFailure(c, "r2", "unavailable");
		// A malformed hold never falls back to receiving the whole offer.
		c.command("clipboard_receive", ",\"requestId\":\"r3\"" + receive +
		                                   "7,\"clipboardEntry\":0,\"clipboardOffer\":5");
		requireTransferFailure(c, "r3", "unavailable");
		for (const char* selection : { "[]", "3", "null", "[0,-1]", "[0,1.5]", "[0,\"1\"]" })
		{
			c.command("clipboard_receive", ",\"requestId\":\"r5\"" + receive +
			                                   "\"h1\",\"clipboardEntry\":0,\"clipboardSelection\":" +
			                                   selection);
			requireTransferFailure(c, "r5", "unavailable");
		}
		c.command("clipboard_receive", ",\"requestId\":\"r6\",\"clipboardDestination\":\"/tmp\","
		                               "\"clipboardOffer\":5,\"clipboardSelection\":[0]");
		requireTransferFailure(c, "r6", "unavailable");
		c.command("clipboard_receive", ",\"requestId\":\"r8\",\"clipboardDestination\":\"/tmp\","
		                               "\"clipboardOffer\":5,\"clipboardEntry\":0");
		requireTransferFailure(c, "r8", "unavailable");

		c.command("clipboard_hold", ",\"requestId\":\"h1\",\"clipboardOffer\":42");
		c.command("clipboard_receive",
		          ",\"requestId\":\"r4\"" + receive + "\"h1\",\"clipboardEntry\":0");
		c.command("clipboard_receive",
		          ",\"requestId\":\"r7\"" + receive + "\"h1\",\"clipboardSelection\":[2,0]");
		c.command("clipboard_release", ",\"requestId\":\"h1\"");
		eventually(
		    [&]
		    {
			    std::lock_guard lock(handler.mutex);
			    return handler.events.size() == 4;
		    },
		    "Hold commands not forwarded");
		require(handler.events == std::vector<std::string>{ "hold h1 42", "receive r4 /tmp h1 0",
		                                                    "select r7 /tmp h1 2 0",
		                                                    "release h1" },
		        "Wrong forwarded hold commands");
		require(handler.received.empty(), "Held receive forwarded as a whole offer");

		SdlClipFileList list;
		for (size_t x = 0; x < SdlLauncher::clipboardListingPage + 1; x++)
		{
			SdlClipFile file;
			file.path = "folder/" + std::to_string(x);
			file.size = x;
			file.modified = 1700000000;
			list.files.push_back(file);
		}
		list.files.front() = {};
		list.files.front().path = "folder";
		list.files.front().directory = true;
		require(c.bridge->sendClipboardListing("h1", list), "Listing not sent");
		for (size_t offset : { size_t(0), SdlLauncher::clipboardListingPage })
		{
			reply = c.next();
			const auto entries =
			    WINPR_JSON_GetObjectItemCaseSensitive(reply.get(), "clipboardEntries");
			require(getString(reply.get(), "type") == "clipboard_listing" &&
			            getString(reply.get(), "requestId") == "h1" &&
			            getNumber(reply.get(), "clipboardEntryCount") == list.files.size() &&
			            getNumber(reply.get(), "clipboardEntryOffset") == offset &&
			            WINPR_JSON_GetArraySize(entries) ==
			                std::min(SdlLauncher::clipboardListingPage, list.files.size() - offset),
			        "Wrong listing page");
			const auto first = WINPR_JSON_GetArrayItem(entries, 0);
			const auto directory = WINPR_JSON_GetObjectItemCaseSensitive(first, "directory");
			if (offset == 0)
				require(getString(first, "path") == "folder" && WINPR_JSON_IsTrue(directory) &&
				            !WINPR_JSON_GetObjectItemCaseSensitive(first, "size"),
				        "Wrong folder entry");
			else
				require(getString(first, "path") == "folder/256" && WINPR_JSON_IsFalse(directory) &&
				            getNumber(first, "size") == 256 &&
				            getNumber(first, "modified") == 1700000000,
				        "Wrong file entry");
		}
		require(!c.bridge->cancelled(), "Hold commands ended the session");
		c.bridge->setClipboardHandler(nullptr);
	}
	void handshakeCapabilities()
	{
		Connection c;
		// prepare emits hello before consuming cancel. No UI or remote connection is needed.
		c.command("cancel");
		std::vector<std::string> arguments;
		std::string error;
		require(!c.bridge->prepare(arguments, error), "Discovery cancellation was ignored");
		auto hello = c.next();
		auto query = SdlLauncher::capabilities();
		require(getString(hello.get(), "type") == "hello" && query, "Missing capability discovery");
		require(getString(hello.get(), "engineVersion") == getString(query.get(), "engineVersion"),
		        "Query and handshake engine versions differ");
		auto helloCaps = WINPR_JSON_GetObjectItemCaseSensitive(hello.get(), "capabilities");
		auto queryCaps = WINPR_JSON_GetObjectItemCaseSensitive(query.get(), "capabilities");
		std::unique_ptr<char, decltype(&free)> helloEncoded(WINPR_JSON_PrintUnformatted(helloCaps), free);
		std::unique_ptr<char, decltype(&free)> queryEncoded(WINPR_JSON_PrintUnformatted(queryCaps), free);
		require(WINPR_JSON_IsArray(helloCaps) && WINPR_JSON_IsArray(queryCaps) &&
		            helloEncoded && queryEncoded && strcmp(helloEncoded.get(), queryEncoded.get()) == 0,
		        "Query and live handshake capabilities differ");
		require(WINPR_JSON_IsArray(WINPR_JSON_GetObjectItemCaseSensitive(hello.get(), "displays")),
		        "Handshake lost its display inventory");
		const std::string listed = queryEncoded.get();
#if defined(WITH_OPENSSL) && OPENSSL_VERSION_NUMBER >= 0x10101000L
		require(listed.find("\"tls_keylog\"") != std::string::npos, "TLS keylog support not advertised");
#else
		require(listed.find("\"tls_keylog\"") == std::string::npos, "Unavailable TLS keylog advertised");
#endif
	}
	void tlsSecretsOptions()
	{
		char directoryTemplate[] = "/private/tmp/freerdp-tls-keylog-XXXXXX";
		const char* created = mkdtemp(directoryTemplate);
		require(created != nullptr, "Cannot create private TLS test directory");
		const std::string directory = created;
		const std::string file = directory + "/secrets";
		const std::string alias = directory + "/alias";
		const std::string linkedDirectory = directory + "/linked";
		int fd = open(file.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
		require(fd >= 0, "Cannot create private TLS test file");
		close(fd);
		require(symlink(file.c_str(), alias.c_str()) == 0 &&
		            symlink(directory.c_str(), linkedDirectory.c_str()) == 0,
		        "Cannot create TLS symlink fixtures");
		auto run = [&](const std::string& fields, bool accepted, bool configured) {
			Connection c;
			const auto args = fields.find("\"arguments\"") == std::string::npos
			                      ? ",\"arguments\":[]" : "";
			c.command("start", args + std::string(",\"displaySelections\":[]") + fields);
			std::vector<std::string> arguments;
			std::string error;
			require(c.bridge->prepare(arguments, error) == accepted, "Wrong TLS start acceptance");
			if (accepted)
			{
				require(arguments.empty(), "TLS start changed ordinary arguments");
				require(c.bridge->applyTlsSecretsFile(c.rdp->context->settings, error),
				        "Cannot apply valid TLS secrets setting");
				const char* actual = freerdp_settings_get_string(c.rdp->context->settings,
				                                               FreeRDP_TlsSecretsFile);
				require((actual != nullptr) == configured, "TLS setting changed without request");
				if (configured)
					require(actual == file, "Wrong TLS secrets file setting");
			}
		};
		run("", true, false);
		run(",\"tlsSecretsFile\":\"" + file + "\"", true, true);
		run(",\"arguments\":[\"/tls:secrets-file:" + file + "\"]", false, false);
		run(",\"arguments\":[\"/tls-secrets-file:" + file + "\"]", false, false);
		run(",\"tlsSecretsFile\":null", false, false);
		run(",\"tlsSecretsFile\":\"\"", false, false);
		run(",\"tlsSecretsFile\":\"relative/path\"", false, false);
		run(",\"tlsSecretsFile\":\"" + alias + "\"", false, false);
		run(",\"tlsSecretsFile\":\"" + linkedDirectory + "/secrets\"", false, false);
		run(",\"tlsSecretsFile\":\"" + directory + "\"", false, false);
		run(",\"tlsSecretsFile\":\"" + directory + "/missing\"", false, false);
		run(",\"tlsSecretsFile\":\"" + file + "\\u0000suffix\"", false, false);
		require(chmod(file.c_str(), 0644) == 0, "Cannot change TLS fixture permissions");
		run(",\"tlsSecretsFile\":\"" + file + "\"", false, false);
		unlink(linkedDirectory.c_str());
		unlink(alias.c_str());
		unlink(file.c_str());
		rmdir(directory.c_str());
	}
	void promptAndStaleResponse()
	{
		Connection c;
		char* username = _strdup("old");
		char* domain = nullptr;
		char* password = nullptr;
		auto auth =
		    std::async(std::launch::async, [&]
		               { return c.bridge->authenticate(&username, &password, &domain, AUTH_NLA); });
		auto request = c.next();
		require(getString(request.get(), "type") == "auth_request", "Missing auth prompt");
		const auto id = getString(request.get(), "requestId");
		c.write(std::string("{\"v\":1,\"type\":\"cancel\",\"sessionId\":\"stale\"}\n"));
		c.command("future_command");
		c.command("auth_response", ",\"requestId\":\"stale\",\"accepted\":true,\"username\":"
		                           "\"wrong\",\"password\":\"synthetic\"");
		require(auth.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout,
		        "Stale response completed auth");
		const auto fields = ",\"requestId\":\"" + id +
		                    "\",\"accepted\":true,\"username\":\"updated\",\"domain\":\"test\","
		                    "\"password\":\"synthetic-only\"";
		const auto frame = std::string("{\"v\":1,\"type\":\"auth_response\",\"sessionId\":\"") +
		                   session + "\"" + fields + "}\n";
		c.write(frame.substr(0, 13));
		require(auth.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout,
		        "Partial frame completed auth");
		c.write(frame.substr(13));
		require(auth.get(), "Valid response rejected");
		require(std::string(username) == "updated" && std::string(domain) == "test" &&
		            std::string(password) == "synthetic-only",
		        "Credentials not applied");
		require(c.bridge->authenticate(&username, &password, &domain, AUTH_NLA),
		        "Credential was not reused for duplicate callback");
		auto again = std::async(
		    std::launch::async,
		    [&] { return c.bridge->authenticate(&username, &password, &domain, AUTH_NLA, true); });
		request = c.next();
		require(WINPR_JSON_IsTrue(WINPR_JSON_GetObjectItemCaseSensitive(request.get(), "rejected")),
		        "Rejected credentials not flagged");
		c.command("cancel");
		require(!again.get() && c.bridge->cancelled(), "Cancellation did not unblock auth");
		free(username);
		free(domain);
		SecureZeroMemory(password, strlen(password));
		free(password);
	}
	void concurrentPromptsAndCertificate()
	{
		Connection c;
		char* username = nullptr;
		char* domain = nullptr;
		char* password = nullptr;
		auto auth =
		    std::async(std::launch::async, [&]
		               { return c.bridge->authenticate(&username, &password, &domain, AUTH_NLA); });
		auto cert = std::async(std::launch::async,
		                       [&]
		                       {
			                       return c.bridge->certificate(
			                           "localhost", 3389, "test", "subject", "issuer", "new",
			                           "oldSubject", "oldIssuer", "old", 0);
		                       });
		auto first = c.next();
		auto second = c.next();
		auto* certRequest =
		    getString(first.get(), "type") == "certificate_request" ? first.get() : second.get();
		require(getString(certRequest, "kind") == "changed" &&
		            getString(certRequest, "oldFingerprint") == "old",
		        "Changed certificate details missing");
		c.command("certificate_response", ",\"requestId\":\"" +
		                                      getString(certRequest, "requestId") +
		                                      "\",\"decision\":\"accept_once\"");
		require(cert.get() == 2, "Temporary certificate decision mapped incorrectly");
		close(c.peer);
		c.peer = -1;
		require(!auth.get(), "Parent EOF did not unblock concurrent authentication");
		free(username);
		free(domain);
		free(password);
	}
	void malformedAndVersion()
	{
		for (const auto& invalid :
		     { std::string("{\"v\":2,\"sessionId\":\"") + session + "\",\"type\":\"focus\"}\n",
		       std::string("invalid\n"), std::string(1024 * 1024 + 1, 'x') })
		{
			Connection c;
			auto cert = std::async(std::launch::async,
			                       [&]
			                       {
				                       return c.bridge->certificate("localhost", 3389, "test",
				                                                    "subject", "issuer", "new",
				                                                    nullptr, nullptr, nullptr, 0);
			                       });
			std::ignore = c.next();
			c.write(invalid);
			require(cert.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
			            cert.get() == 0 && c.bridge->cancelled(),
			        "Malformed input did not unblock certificate decision");
		}
	}
	void focusKeepsMaximizedWindows()
	{
		require(SdlLauncher::focusRestoresWindow(SDL_WINDOW_MINIMIZED) &&
		            SdlLauncher::focusRestoresWindow(SDL_WINDOW_MINIMIZED | SDL_WINDOW_RESIZABLE),
		        "Focus did not restore a minimized window");
		require(!SdlLauncher::focusRestoresWindow(SDL_WINDOW_MAXIMIZED | SDL_WINDOW_RESIZABLE) &&
		            !SdlLauncher::focusRestoresWindow(SDL_WINDOW_FULLSCREEN) &&
		            !SdlLauncher::focusRestoresWindow(SDL_WINDOW_RESIZABLE),
		        "Focus restored a maximized, fullscreen or normal window");
	}
	void lifecycle()
	{
		Connection c;
		c.bridge->state("connected");
		std::ignore = c.next();
		c.bridge->state("reconnecting");
		std::ignore = c.next();
		std::ignore = freerdp_settings_set_bool(c.rdp->context->settings,
		                                        FreeRDP_AutoReconnectionEnabled, TRUE);
		std::ignore = freerdp_settings_set_uint32(c.rdp->context->settings,
		                                          FreeRDP_AutoReconnectMaxRetries, 5);
		require(c.bridge->retry(4) >= 0 && c.bridge->retry(5) == -1, "Retry budget incorrect");
		auto retry = c.next();
		require(getString(retry.get(), "type") == "retry", "Retry event missing");
		c.bridge->ended(1, "Synthetic loss");
		auto ended = c.next();
		require(getString(ended.get(), "outcome") == "retries_exhausted" &&
		            WINPR_JSON_IsTrue(
		                WINPR_JSON_GetObjectItemCaseSensitive(ended.get(), "hadConnected")),
		        "Wrong terminal loss outcome");
	}
	void terminalDistinctions()
	{
		{
			Connection c;
			c.bridge->state("connected");
			std::ignore = c.next();
			c.bridge->ended(131, "Synthetic network loss with retries disabled");
			auto ended = c.next();
			require(getString(ended.get(), "outcome") == "disconnected",
			        "Network loss mislabeled client error");
			require(WINPR_JSON_GetNumberValue(WINPR_JSON_GetObjectItemCaseSensitive(ended.get(), "errorCode")) == FREERDP_ERROR_CONNECT_FAILED,
			        "Transport failure without server error information must not report success");
		}
		{
			Connection c;
			c.bridge->state("connected");
			std::ignore = c.next();
			c.bridge->ended(-1, "Synthetic local exception");
			auto ended = c.next();
			require(getString(ended.get(), "outcome") == "client_error",
			        "Local client exception mislabeled transport loss");
		}
		{
			Connection c;
			c.bridge->setupFailed("Synthetic missing display");
			auto ended = c.next();
			const auto code = WINPR_JSON_GetNumberValue(
			    WINPR_JSON_GetObjectItemCaseSensitive(ended.get(), "errorCode"));
			require(getString(ended.get(), "outcome") == "initial_failure" &&
			            code == FREERDP_ERROR_CONNECT_FAILED,
			        "Setup error is not a valid unsigned FreeRDP error code");
		}
		{
			Connection c;
			c.bridge->state("connected");
			std::ignore = c.next();
			std::ignore = freerdp_settings_set_bool(c.rdp->context->settings,
			                                        FreeRDP_AutoReconnectionEnabled, TRUE);
			std::ignore = c.bridge->retry(0);
			std::ignore = c.next();
			freerdp_set_last_error(c.rdp->context, FREERDP_ERROR_CONNECT_WRONG_PASSWORD);
			c.bridge->ended(131, "Synthetic authentication failure");
			auto ended = c.next();
			require(getString(ended.get(), "outcome") == "authentication_failed",
			        "Retry authentication failure mislabeled exhaustion");
		}
		{
			Connection c;
			c.bridge->state("connected");
			std::ignore = c.next();
			freerdp_set_error_info(c.rdp->context->rdp, ERRINFO_LOGOFF_BY_USER);
			c.bridge->ended(11, "Synthetic remote logoff with DISCONNECT_BY_USER exit mapping");
			auto ended = c.next();
			require(getString(ended.get(), "outcome") == "remote_logoff",
			        "Remote logoff mislabeled connection loss");
		}
		{
			Connection c;
			c.bridge->state("connected");
			std::ignore = c.next();
			c.bridge->cancel();
			c.bridge->ended(0, "Synthetic local close");
			auto ended = c.next();
			require(getString(ended.get(), "outcome") == "cancelled",
			        "Deliberate close mislabeled connection loss");
		}
	}

	void reconnectPolicyExclusions()
	{
		for (unsigned scenario = 0; scenario < 4; ++scenario)
		{
			Connection c;
			static unsigned calls = 0;
			calls = 0;
			c.rdp->RetryDialog = [](freerdp*, const char*, size_t, void*) -> SSIZE_T { ++calls; return -1; };
			std::ignore = freerdp_settings_set_bool(c.rdp->context->settings, FreeRDP_AutoReconnectionEnabled, scenario != 0);
			if (scenario == 1)
				freerdp_set_error_info(c.rdp->context->rdp, ERRINFO_LOGOFF_BY_USER);
			if (scenario == 2)
				freerdp_set_last_error(c.rdp->context, FREERDP_ERROR_CONNECT_WRONG_PASSWORD);
			if (scenario == 3)
				freerdp_set_last_error(c.rdp->context, FREERDP_ERROR_CONNECT_CANCELLED);
			require(!client_auto_reconnect_ex(c.rdp, nullptr) && calls == 0,
			        "Disabled retries, server logoff, rejected credentials, and cancellation must not attempt recovery");
		}
	}

}
int main()
{
	try
	{
		handshakeCapabilities();
		mouseWheelOptions();
		tlsSecretsOptions();
		promptAndStaleResponse();
		concurrentPromptsAndCertificate();
		malformedAndVersion();
		focusKeepsMaximizedWindows();
		lifecycle();
		terminalDistinctions();
		reconnectPolicyExclusions();
		performanceOverlayStyles();
		windowGeometryOptions();
		screenRefresh();
		closeConfirmation();
		closeCancellationAndEOF();
		thumbnailBoundsAndDisable();
		thumbnailBackpressureTeardown();
		windowGeometryReporting();
		clipboardTransfers();
		clipboardProgressBacklog();
		clipboardListingBacklog();
		clipboardHolds();
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
	std::cout
	    << "Launcher transport prompt, framing, EOF, cancellation, lifecycle, close confirmation, and thumbnail tests passed\n";
	return 0;
}
