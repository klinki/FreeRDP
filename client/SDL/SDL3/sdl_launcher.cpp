/**
 * FreeRDP SDL3 private native launcher bridge.
 * Copyright 2026 FreeRDP contributors. Licensed under Apache-2.0.
 */
#include "sdl_hosted.hpp"
#include "sdl_hosted_surface.hpp"
#include "sdl_launcher.hpp"
#include "sdl_context.hpp"
#include "sdl_utils.hpp"
#include <CoreGraphics/CoreGraphics.h>
#include <CoreFoundation/CoreFoundation.h>
#include <ColorSync/ColorSync.h>
#include <ImageIO/ImageIO.h>
#include <freerdp/crypto/crypto.h>
#include <cctype>
#include <winpr/crt.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef WITH_OPENSSL
#include <openssl/opensslv.h>
#endif
#include <freerdp/error.h>
#include <freerdp/crypto/certificate.h>

namespace
{
	SdlLauncher* launcher = nullptr;
	constexpr unsigned bridgeProtocolVersion = 1;
	constexpr char escapedNul[] = "\\u0000";
#if defined(WITH_OPENSSL) && OPENSSL_VERSION_NUMBER >= 0x10101000L
	constexpr bool tlsKeylogSupported = true;
#else
	constexpr bool tlsKeylogSupported = false;
#endif
	constexpr const char* bridgeCapabilities[] = {
		"auth", "certificate", "focus", "retry", "display_uuid", "per_monitor_scaling",
		"dynamic_resolution", "multimon", "close_confirmation", "session_thumbnail",
		"dock_accessory", "primary_monitor", "reverse_mouse_wheel", "performance_monitoring", "performance_overlay_styles", "window_geometry", "screen_refresh", "screen_refresh_modes", "hosted_render", "hosted_multimon"
	};
	// The nonconnecting query and the live handshake must advertise the same features.
	bool addCapabilities(WINPR_JSON* message)
	{
		auto array = WINPR_JSON_AddArrayToObject(message, "capabilities");
		if (!array)
			return false;
		for (const auto capability : bridgeCapabilities)
		{
			SdlLauncher::Json item(WINPR_JSON_CreateString(capability), WINPR_JSON_Delete);
			if (!item || !WINPR_JSON_AddItemToArray(array, item.get()))
				return false;
			std::ignore = item.release();
		}
		if (tlsKeylogSupported)
		{
			SdlLauncher::Json item(WINPR_JSON_CreateString("tls_keylog"), WINPR_JSON_Delete);
			if (!item || !WINPR_JSON_AddItemToArray(array, item.get()))
				return false;
			std::ignore = item.release();
		}
		return true;
	}
	bool validTlsSecretsFile(const std::string& path)
	{
		if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX ||
		    path.find('\0') != std::string::npos)
			return false;
		int directory = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (directory < 0)
			return false;
		bool valid = false;
		size_t begin = 1;
		while (begin < path.size())
		{
			const auto end = path.find('/', begin);
			const auto component = path.substr(begin, end - begin);
			if (component.empty() || component == "." || component == "..")
				break;
			const bool last = end == std::string::npos;
			const int next = openat(directory, component.c_str(),
			                        O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (last ? 0 : O_DIRECTORY));
			if (next < 0)
				break;
			close(directory);
			directory = next;
			if (last)
			{
				struct stat file{};
				struct statfs filesystem{};
				valid = fstat(directory, &file) == 0 && S_ISREG(file.st_mode) &&
				        file.st_uid == geteuid() && (file.st_mode & 077) == 0 &&
				        (file.st_mode & 0600) == 0600 && fstatfs(directory, &filesystem) == 0 &&
				        (filesystem.f_flags & MNT_LOCAL) != 0;
				break;
			}
			begin = end + 1;
		}
		close(directory);
		return valid;
	}
	constexpr size_t maxFrame = 1024 * 1024;
	constexpr size_t maxThumbnailPNG = 262144;
	// Only owned, already downsampled BGRA pixels reach the encoding worker.
	std::string thumbnailPNG(const std::vector<BYTE>& pixels, UINT32 width, UINT32 height,
	                         bool straightAlpha = false)
	{
		std::string result;
		auto color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		auto provider = CGDataProviderCreateWithData(nullptr, pixels.data(), pixels.size(), nullptr);
		auto image = color && provider
		                 ? CGImageCreate(width, height, 8, 32, width * 4, color,
		                                 kCGBitmapByteOrder32Little |
		                                     (straightAlpha ? kCGImageAlphaFirst
		                                                    : kCGImageAlphaPremultipliedFirst),
		                                 provider, nullptr, false, kCGRenderingIntentDefault)
		                 : nullptr;
		auto data = CFDataCreateMutable(kCFAllocatorDefault, 0);
		auto destination = image && data
		                       ? CGImageDestinationCreateWithData(data, CFSTR("public.png"), 1, nullptr)
		                       : nullptr;
		if (destination)
		{
			CGImageDestinationAddImage(destination, image, nullptr);
			if (CGImageDestinationFinalize(destination))
			{
				const auto size = CFDataGetLength(data);
				if (size > 0 && static_cast<size_t>(size) <= maxThumbnailPNG)
				{
					std::unique_ptr<char, decltype(&free)> encoded(
					    crypto_base64_encode(CFDataGetBytePtr(data), static_cast<size_t>(size)), free);
					if (encoded && strlen(encoded.get()) <= 350000)
						result = encoded.get();
				}
			}
			CFRelease(destination);
		}
		if (data) CFRelease(data);
		if (image) CGImageRelease(image);
		if (provider) CGDataProviderRelease(provider);
		if (color) CGColorSpaceRelease(color);
		return result;
	}
	WINPR_JSON* item(WINPR_JSON* obj, const char* key)
	{
		return WINPR_JSON_GetObjectItemCaseSensitive(obj, key);
	}
	std::string str(WINPR_JSON* obj, const char* key)
	{
		const auto value = WINPR_JSON_GetStringValue(item(obj, key));
		return value ? value : "";
	}
	void text(WINPR_JSON* obj, const char* key, const char* value)
	{
		std::ignore = WINPR_JSON_AddStringToObject(obj, key, value ? value : "");
	}
	void number(WINPR_JSON* obj, const char* key, double value)
	{
		std::ignore = WINPR_JSON_AddNumberToObject(obj, key, value);
	}
	void boolean(WINPR_JSON* obj, const char* key, bool value)
	{
		std::ignore = WINPR_JSON_AddBoolToObject(obj, key, value);
	}
	std::string thumbprint(const char* value, DWORD flags)
	{
		if (!value)
			return {};
		if (!(flags & VERIFY_CERT_FLAG_FP_IS_PEM))
			return value;
		auto cert = freerdp_certificate_new_from_pem(value);
		if (!cert)
			return {};
		char* fingerprint = freerdp_certificate_get_fingerprint(cert);
		const std::string result = fingerprint ? fingerprint : "";
		free(fingerprint);
		freerdp_certificate_free(cert);
		return result;
	}
	// Password and bridge overrides are never accepted as FreeRDP arguments in managed mode.
	bool allowedArgument(const std::string& value)
	{
		if (value.empty() || (value.front() != '/' && value.front() != '+' && value.front() != '-'))
			return false; // No .rdp files, response files, positional paths, or embedded
			              // credentials.
		const auto begin = value.find_first_not_of("/+-");
		const auto separator = value.find_first_of(":=", begin);
		if (begin == std::string::npos)
			return false;
		auto key = value.substr(begin, separator - begin);
		std::transform(key.begin(), key.end(), key.begin(),
		               [](unsigned char c) { return std::tolower(c); });
		const char* blocked[] = { "p",
			                      "password",
			                      "gp",
			                      "gateway",
			                      "g",
			                      "pth",
			                      "from-stdin",
			                      "args-from",
			                      "credentials-delegation",
			                      "reconnect-cookie",
			                      "assistance",
			                      "gat",
			                      "proxy",
			                      "auth-only",
			                      "smartcard",
			                      "smartcard-logon",
			                      "aad",
			                      "azure",
			                      "remote-app",
			                      "app",
			                      "load-balance-info",
			                      "tune",
			                      "cert",
			                      "cert-ignore",
			                      "cert-tofu",
			                      "cert-name",
			                      "cert-deny",
			                      "sec-ext",
			                      "restricted-admin",
			                      "restrictedadmin",
			                      "remote-credential-guard",
			                      "authentication",
			                      "force-console-callbacks",
			                      "list",
			                      "help",
			                      "version",
			                      "buildconfig",
			                      "monitors",
			                      "sdl-monitor-scale",
			                      "launcher-fd",
			                      "launcher-session",
			                      "log-level",
			                      "log-filters",
			                      "tls-secrets-file" };
		for (const auto entry : blocked)
			if (key == entry)
				return false;
		std::string options = separator == std::string::npos ? "" : value.substr(separator + 1);
		std::transform(options.begin(), options.end(), options.begin(),
		               [](unsigned char c) { return std::tolower(c); });
		if ((key == "sec" && (options.find("ext") != std::string::npos ||
		                      options.find("aad") != std::string::npos)) ||
		    (key == "tls" && options.find("secrets") != std::string::npos))
			return false;
		return key.rfind("launcher", 0) != 0;
	}
}

SdlLauncher::SdlLauncher(int fd, std::string sessionId, rdpContext* context)
    : _fd(fd), _sessionId(std::move(sessionId)), _context(context)
{
	launcher = this;
	int yes = 1;
	std::ignore = setsockopt(_fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
	_reader = std::thread(&SdlLauncher::readLoop, this);
	_writer = std::thread(&SdlLauncher::writeLoop, this);
	_thumbnailWorker = std::thread(&SdlLauncher::thumbnailLoop, this);
}
SdlLauncher::~SdlLauncher()
{
	if (!_terminal)
		terminal(_hadConnected ? "client_error" : "initial_failure", -1,
		         "Client did not complete the session lifecycle");
	{
		std::unique_lock lock(_mutex);
		_condition.wait_for(lock, std::chrono::milliseconds(750),
		                    [&] { return _outbound.empty() && !_windowGeometryPending && !_writing; });
	}
	_closing = true;
	_condition.notify_all();
	shutdown(_fd, SHUT_RDWR);
	if (_reader.joinable())
		_reader.join();
	if (_writer.joinable())
		_writer.join();
	if (_thumbnailWorker.joinable())
		_thumbnailWorker.join();
	close(_fd);
	launcher = nullptr;
}
SdlLauncher* SdlLauncher::active()
{
	return launcher;
}
SdlLauncher::Json SdlLauncher::capabilities()
{
	Json result(WINPR_JSON_CreateObject(), WINPR_JSON_Delete);
	if (!result || !WINPR_JSON_AddIntegerToObject(result.get(), "schemaVersion", 1) ||
	    !WINPR_JSON_AddStringToObject(result.get(), "client", "sdl3") ||
	    !WINPR_JSON_AddStringToObject(result.get(), "engineVersion", freerdp_get_version_string()) ||
	    !WINPR_JSON_AddIntegerToObject(result.get(), "bridgeProtocolVersion", bridgeProtocolVersion) ||
	    !addCapabilities(result.get()))
		return { nullptr, WINPR_JSON_Delete };
	return result;
}
SdlLauncher::Json SdlLauncher::message(const char* type)
{
	Json result(WINPR_JSON_CreateObject(), WINPR_JSON_Delete);
	number(result.get(), "v", bridgeProtocolVersion);
	text(result.get(), "type", type);
	text(result.get(), "sessionId", _sessionId.c_str());
	return result;
}
bool SdlLauncher::send(Json event)
{
	std::unique_ptr<char, decltype(&free)> encoded(WINPR_JSON_PrintUnformatted(event.get()), free);
	if (!encoded)
		return false;
	std::lock_guard lock(_mutex);
	if (_closing || _outbound.size() >= 128)
		return false;
	// Deliver the newest normal size before the terminal event, even if the
	// writer has been busy with authentication/control traffic.
	if (str(event.get(), "type") == "ended" && _windowGeometryPending)
	{
		std::unique_ptr<char, decltype(&free)> size(WINPR_JSON_PrintUnformatted(_windowGeometryPending.get()), free);
		if (size) _outbound.emplace_back(std::string(size.get()) + "\n");
		_windowGeometryPending.reset();
	}
	_outbound.emplace_back(std::string(encoded.get()) + "\n");
	_condition.notify_all();
	return true;
}
void SdlLauncher::writeLoop()
{
	while (!_closing)
	{
		std::string frame;
		bool telemetry=false;
		{
			std::unique_lock lock(_mutex);
			_condition.wait(lock, [&] { return _closing || !_outbound.empty() || _windowGeometryPending || _performancePending; });
			if (_closing)
				break;
            if(!_outbound.empty()) {
                frame = std::move(_outbound.front()); _outbound.pop_front();
            } else if (_windowGeometryPending) {
                auto event = std::move(_windowGeometryPending);
                std::unique_ptr<char, decltype(&free)> encoded(WINPR_JSON_PrintUnformatted(event.get()), free);
                if (!encoded) continue;
                frame = std::string(encoded.get()) + "\n";
            } else {
                telemetry=true;
                auto event=std::move(_performancePending);
                lock.unlock();
                std::unique_ptr<char,decltype(&free)> encoded(WINPR_JSON_PrintUnformatted(event.get()),free);
                if(!encoded) continue;
                frame=std::string(encoded.get())+"\n"; lock.lock();
            }
			_writing = true;
		}
		size_t offset = 0;
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!_closing && offset < frame.size())
		{
            if(telemetry && offset==0) {
                std::lock_guard lock(_mutex);
                if(!_outbound.empty()) break;
            }
			pollfd fd{ _fd, POLLOUT, 0 };
			const int ready = poll(&fd, 1, 100);
			if (ready < 0 && errno == EINTR)
				continue;
            if(telemetry && std::chrono::steady_clock::now()>deadline) {
                if(offset==0) break;
                // Finish an already-started frame without holding producer locks.
                deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
            }
			if (ready < 0 || (!telemetry && std::chrono::steady_clock::now() > deadline))
			{
				cancel();
				break;
			}
			if (ready == 0)
				continue;
			const auto n = ::send(_fd, frame.data() + offset, frame.size() - offset, MSG_DONTWAIT);
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			if (n <= 0)
			{
				cancel();
				break;
			}
			offset += static_cast<size_t>(n);
		}
		{
			std::lock_guard lock(_mutex);
			_writing = false;
		}
		_condition.notify_all();
	}
}
void SdlLauncher::readLoop()
{
	std::string buffer;
	char bytes[4096];
	while (!_closing && !_cancelled)
	{
		const auto n = recv(_fd, bytes, sizeof(bytes), 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		buffer.append(bytes, static_cast<size_t>(n));
		memset(bytes, 0, sizeof(bytes));
		if (buffer.size() > maxFrame && buffer.find('\n') == std::string::npos)
			break;
		size_t end = 0;
		while ((end = buffer.find('\n')) != std::string::npos)
		{
			// JSON can encode a NUL as \u0000, which the generic string API truncates.
			const auto nul = std::search(buffer.begin(), buffer.begin() + end,
			                             escapedNul, escapedNul + sizeof(escapedNul) - 1,
			                             [](char a, char b) {
				                             return std::tolower(static_cast<unsigned char>(a)) == b;
			                             });
			if (end == 0 || end > maxFrame || buffer.find('\0', 0) < end ||
			    nul != buffer.begin() + end)
			{
				cancel();
				return;
			}
			Json event(WINPR_JSON_ParseWithLength(buffer.data(), end), WINPR_JSON_Delete);
			std::fill(buffer.begin(), buffer.begin() + static_cast<ptrdiff_t>(end), '\0');
			buffer.erase(0, end + 1);
			if (!receive(std::move(event)))
			{
				cancel();
				return;
			}
		}
	}
	std::fill(buffer.begin(), buffer.end(), '\0');
	if (!_closing)
		cancel();
}
bool SdlLauncher::receive(Json event)
{
	if (!event || !WINPR_JSON_IsObject(event.get()) ||
	    WINPR_JSON_GetNumberValue(item(event.get(), "v")) != 1)
		return false;
	if (str(event.get(), "sessionId") != _sessionId)
		return true;
	const auto type = str(event.get(), "type");
    if(type == "performance_control") {
        const auto enabled=item(event.get(),"performanceEnabled");
        const auto overlay=item(event.get(),"performanceOverlayVisible");
        if(!_performanceAvailable || !WINPR_JSON_IsBool(enabled) || !WINPR_JSON_IsBool(overlay)) return false;
        const bool on=WINPR_JSON_IsTrue(enabled),show=WINPR_JSON_IsTrue(overlay);
        if(show && !on) return false;
        const auto generation=item(event.get(),"performanceGeneration");
        if(generation && (!WINPR_JSON_IsNumber(generation) || WINPR_JSON_GetNumberValue(generation)<0 ||
            !std::isfinite(WINPR_JSON_GetNumberValue(generation)) || std::floor(WINPR_JSON_GetNumberValue(generation))!=WINPR_JSON_GetNumberValue(generation) ||
            WINPR_JSON_GetNumberValue(generation)>9007199254740991.0)) return false;
        const auto style=item(event.get(),"performanceOverlayStyle");
        if(style && (!WINPR_JSON_IsString(style) ||
            (str(event.get(),"performanceOverlayStyle")!="panel" && str(event.get(),"performanceOverlayStyle")!="quake"))) return false;
        _performanceMask=(on?1U:0U)|(show?2U:0U)|(style && str(event.get(),"performanceOverlayStyle")=="quake" ? 4U:0U);
        _performanceGeneration=generation?static_cast<uint64_t>(WINPR_JSON_GetNumberValue(generation)):0;
        return true;
    }
	if (type == "cancel")
	{
		cancel();
		return true;
	}
	if (type == "refresh_screen")
	{
		SdlRefreshMode mode = SdlRefreshMode::Server;
		const auto requested = item(event.get(), "refreshMode");
		if (requested && (!WINPR_JSON_IsString(requested) || !sdlParseRefreshMode(str(event.get(), "refreshMode"), mode))) return false;
		if (_connected && !_cancelled && !_terminal)
			_screenRefresh.fetch_or(sdlRefreshBit(mode));
		return true;
	}
	if (type == "layout")
		return hostedLayout(event.get());
	if (type == "input")
		return hostedInput(event.get());
	if (type == "focus_state")
		return hostedFocus(event.get());
	if (type == "occlusion")
		return hostedOcclusion(event.get());
	if (type == "focus")
	{
		_focus = true;
		return true;
	}
	if (type == "close_response")
	{
		bool accepted = false;
		{
			std::lock_guard lock(_mutex);
			const auto value = item(event.get(), "accepted");
			if (_closeRequest.empty() || str(event.get(), "requestId") != _closeRequest ||
			    !WINPR_JSON_IsBool(value))
				return true;
			accepted = WINPR_JSON_IsTrue(value);
			_closeRequest.clear();
		}
		if (accepted) cancel();
		return true;
	}
	if (type == "thumbnail_request")
	{
		std::lock_guard lock(_mutex);
		const auto enabled = item(event.get(), "thumbnailsEnabled");
		if (WINPR_JSON_IsFalse(enabled))
		{
			_thumbnailEnabled = false;
			++_thumbnailEpoch;
			_thumbnail = {};
			_thumbnailRequest.clear();
			_outbound.erase(std::remove_if(_outbound.begin(), _outbound.end(), [](const auto& frame) {
				return frame.find("\"type\":\"thumbnail\"") != std::string::npos;
			}), _outbound.end());
			_condition.notify_all();
			return true;
		}
		const auto id = str(event.get(), "requestId");
		const auto now = std::chrono::steady_clock::now();
		if (!_connected || _cancelled || _terminal || id.empty() || id.size() > 128 ||
		    now - _lastThumbnailRequest < std::chrono::seconds(2))
			return true;
		_lastThumbnailRequest = now;
		_thumbnailEnabled = true;
		_thumbnailRequest = id; // At most one pending request and one owned frame.
		_condition.notify_all();
		return true;
	}
	std::lock_guard lock(_mutex);
	if (type == "start")
	{
        const auto supported=item(event.get(),"performanceSupported");
        if(supported && !WINPR_JSON_IsBool(supported)) return false;
        _performanceAvailable=WINPR_JSON_IsTrue(supported);
		if (_started)
			return false;
		const auto confirm = item(event.get(), "confirmSessionClose");
		const auto thumbnails = item(event.get(), "thumbnailsEnabled");
		const auto reverseWheel = item(event.get(), "reverseMouseWheel");
		const auto remember = item(event.get(), "rememberWindowSize");
		const auto windowSize = item(event.get(), "windowSize");
		if ((confirm && !WINPR_JSON_IsBool(confirm)) ||
		    (thumbnails && !WINPR_JSON_IsBool(thumbnails)) ||
		    (reverseWheel && !WINPR_JSON_IsBool(reverseWheel)) ||
		    (remember && !WINPR_JSON_IsBool(remember)))
			return false;
		if (windowSize)
		{
			if (!WINPR_JSON_IsTrue(remember) || !WINPR_JSON_IsObject(windowSize)) return false;
			const auto width = item(windowSize, "width"), height = item(windowSize, "height");
			const auto w = WINPR_JSON_GetNumberValue(width), h = WINPR_JSON_GetNumberValue(height);
			if (!WINPR_JSON_IsNumber(width) || !WINPR_JSON_IsNumber(height) ||
			    !std::isfinite(w) || !std::isfinite(h) || w < 64 || w > 16384 || h < 64 || h > 16384 ||
			    std::floor(w) != w || std::floor(h) != h) return false;
			_restoreWindowSize = { static_cast<int>(w), static_cast<int>(h) };
		}
		_confirmSessionClose = WINPR_JSON_IsTrue(confirm);
		_thumbnailEnabled = WINPR_JSON_IsTrue(thumbnails);
		_reverseMouseWheel = WINPR_JSON_IsTrue(reverseWheel);
		_rememberWindowSize = WINPR_JSON_IsTrue(remember);
		_started = true;
		_start = std::move(event);
	}
	else if (type == "auth_response" || type == "certificate_response")
	{
		const auto found = _pending.find(str(event.get(), "requestId"));
		if (found == _pending.end())
			return true; // Ignore late/duplicate decisions.
		if (found->second.type != type || found->second.response)
			return true;
		found->second.response = std::move(event);
	}
	else
		return true; // Future/unknown commands cannot alter the current session.
	_condition.notify_all();
	return true;
}
SdlLauncher::Json SdlLauncher::request(Json event, const char* responseType)
{
	if (_cancelled)
		return Json(nullptr, WINPR_JSON_Delete);
	std::string id;
	{
		std::lock_guard lock(_mutex);
		id = _sessionId + ":" + std::to_string(++_nextRequest);
		_pending.emplace(id, Pending{ responseType, Json(nullptr, WINPR_JSON_Delete) });
	}
	text(event.get(), "requestId", id.c_str());
	if (!send(std::move(event)))
		cancel();
	std::unique_lock lock(_mutex);
	_condition.wait(lock, [&] { return _cancelled || _pending.at(id).response != nullptr; });
	auto result = std::move(_pending.at(id).response);
	_pending.erase(id);
	return result;
}
void SdlLauncher::cancel()
{
	if (_cancelled.exchange(true))
		return;
	{
		std::lock_guard lock(_mutex);
		_thumbnailEnabled = false;
		++_thumbnailEpoch;
		_thumbnail = {};
		_thumbnailRequest.clear();
		_closeRequest.clear();
		_outbound.erase(std::remove_if(_outbound.begin(), _outbound.end(), [](const auto& frame) {
			return frame.find("\"type\":\"thumbnail\"") != std::string::npos;
		}), _outbound.end());
	}
	_condition.notify_all();
	std::ignore = freerdp_abort_connect_context(_context);
	std::ignore = sdl_push_quit();
}
bool SdlLauncher::closeConfirmationEnabled() const
{
	return _confirmSessionClose;
}
bool SdlLauncher::thumbnailsEnabled() const
{
	return _thumbnailEnabled;
}
bool SdlLauncher::reverseMouseWheel() const
{
	return _reverseMouseWheel;
}
bool SdlLauncher::requestClose()
{
	if (!_confirmSessionClose || _cancelled || _terminal)
	{
		cancel();
		return false;
	}
	std::string id;
	{
		std::lock_guard lock(_mutex);
		if (!_closeRequest.empty())
			return false;
		id = _sessionId + ":close:" + std::to_string(++_nextRequest);
		_closeRequest = id;
	}
	yieldActivationToLauncher();
	auto event = message("close_request");
	text(event.get(), "requestId", id.c_str());
	if (!send(std::move(event))) cancel();
	return true;
}
bool SdlLauncher::captureThumbnail(const BYTE* bgra, UINT32 width, UINT32 height, UINT32 stride)
{
	if (!bgra || width == 0 || height == 0 || width > 65536 || height > 65536 ||
	    stride < static_cast<UINT64>(width) * 4 || !_thumbnailEnabled || !_connected ||
	    _cancelled || _terminal)
		return false;
	UINT64 epoch;
	{
		std::lock_guard lock(_mutex);
		const auto now = std::chrono::steady_clock::now();
		if (now - _lastThumbnailFrame < std::chrono::seconds(1))
			return false;
		_lastThumbnailFrame = now;
		epoch = _thumbnailEpoch;
	}
	const double scale = std::min({ 1.0, 320.0 / width, 200.0 / height });
	Thumbnail frame;
	frame.width = std::max(1u, static_cast<UINT32>(width * scale));
	frame.height = std::max(1u, static_cast<UINT32>(height * scale));
	frame.pixels.resize(static_cast<size_t>(frame.width) * frame.height * 4);
	for (UINT32 y = 0; y < frame.height; y++)
	{
		const auto sourceY = static_cast<UINT64>(y) * height / frame.height;
		for (UINT32 x = 0; x < frame.width; x++)
		{
			const auto sourceX = static_cast<UINT64>(x) * width / frame.width;
			const auto source = bgra + sourceY * stride + sourceX * 4;
			auto target = frame.pixels.data() + (static_cast<size_t>(y) * frame.width + x) * 4;
			memcpy(target, source, 3);
			target[3] = 255;
		}
	}
	{
		std::lock_guard lock(_mutex);
		if (!_thumbnailEnabled || _cancelled || _terminal || epoch != _thumbnailEpoch)
			return false;
		_thumbnail = std::move(frame);
	}
	_condition.notify_all();
	return true;
}
void SdlLauncher::thumbnailLoop()
{
	while (!_closing)
	{
		Thumbnail frame;
		std::string id;
		UINT64 epoch;
		{
			std::unique_lock lock(_mutex);
			_condition.wait(lock, [&] {
				return _closing || (_thumbnailEnabled && _connected && !_cancelled && !_terminal &&
				                    !_thumbnailRequest.empty() && !_thumbnail.pixels.empty());
			});
			if (_closing) break;
			frame = _thumbnail;
			id = std::move(_thumbnailRequest);
			_thumbnailRequest.clear();
			epoch = _thumbnailEpoch;
		}
		const auto png = thumbnailPNG(frame.pixels, frame.width, frame.height);
		if (png.empty()) continue;
		auto event = message("thumbnail");
		text(event.get(), "requestId", id.c_str());
		text(event.get(), "pngBase64", png.c_str());
		number(event.get(), "width", frame.width);
		number(event.get(), "height", frame.height);
		std::unique_ptr<char, decltype(&free)> encoded(WINPR_JSON_PrintUnformatted(event.get()), free);
		if (!encoded) continue;
		{
			std::lock_guard lock(_mutex);
			if (_closing || _cancelled || _terminal || !_thumbnailEnabled || !_connected ||
			    epoch != _thumbnailEpoch || _outbound.size() >= 128)
				continue;
			_outbound.emplace_back(std::string(encoded.get()) + "\n");
		}
		_condition.notify_all();
	}
}
bool SdlLauncher::cancelled() const
{
	return _cancelled;
}
bool SdlLauncher::hadConnected() const
{
	return _hadConnected;
}

std::vector<std::pair<std::string, UINT32>> SdlLauncher::displays(WINPR_JSON* array)
{
	std::vector<std::pair<std::string, UINT32>> result;
	CGDirectDisplayID cgIds[64];
	uint32_t count = 0;
	if (CGGetActiveDisplayList(64, cgIds, &count) != kCGErrorSuccess)
		return result;
	int n = 0;
	auto ids = SDL_GetDisplays(&n);
	for (int i = 0; ids && i < n; i++)
	{
		SDL_Rect bounds{};
		if (!SDL_GetDisplayBounds(ids[i], &bounds))
			continue;
		CGDirectDisplayID matched = 0;
		size_t matches = 0;
		for (uint32_t j = 0; j < count; j++)
		{
			const auto rect = CGDisplayBounds(cgIds[j]);
			if (std::abs(rect.origin.x - bounds.x) < 0.5 &&
			    std::abs(rect.origin.y - bounds.y) < 0.5 &&
			    std::abs(rect.size.width - bounds.w) < 0.5 &&
			    std::abs(rect.size.height - bounds.h) < 0.5)
			{
				matched = cgIds[j];
				matches++;
			}
		}
		std::string uuid;
		if (matches == 1)
		{
			auto ref = CGDisplayCreateUUIDFromDisplayID(matched);
			auto value = ref ? CFUUIDCreateString(kCFAllocatorDefault, ref) : nullptr;
			char chars[128]{};
			if (value && CFStringGetCString(value, chars, sizeof(chars), kCFStringEncodingUTF8))
				uuid = chars;
			if (value)
				CFRelease(value);
			if (ref)
				CFRelease(ref);
		}
		result.emplace_back(uuid, ids[i]);
		if (array)
		{
			auto obj = WINPR_JSON_CreateObject();
			number(obj, "id", ids[i]);
			text(obj, "uuid", uuid.c_str());
			text(obj, "name", SDL_GetDisplayName(ids[i]));
			number(obj, "x", bounds.x);
			number(obj, "y", bounds.y);
			number(obj, "width", bounds.w);
			number(obj, "height", bounds.h);
			const auto mode = SDL_GetCurrentDisplayMode(ids[i]);
			const double density = mode ? mode->pixel_density : SDL_GetDisplayContentScale(ids[i]);
			number(obj, "pixelWidth", std::round(bounds.w * density));
			number(obj, "pixelHeight", std::round(bounds.h * density));
			number(obj, "scale", SDL_GetDisplayContentScale(ids[i]));
			std::ignore = WINPR_JSON_AddItemToArray(array, obj);
		}
	}
	SDL_free(ids);
	return result;
}
bool SdlLauncher::prepare(std::vector<std::string>& arguments, std::string& error)
{
	auto hello = message("hello");
	text(hello.get(), "engineVersion", freerdp_get_version_string());
	if (!addCapabilities(hello.get()))
	{
		error = "Cannot encode launcher capabilities";
		return false;
	}
	std::ignore = displays(WINPR_JSON_AddArrayToObject(hello.get(), "displays"));
	if (!send(std::move(hello)))
	{
		error = "Cannot send launcher handshake";
		return false;
	}
	Json start(nullptr, WINPR_JSON_Delete);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!_cancelled)
	{
		{
			std::unique_lock lock(_mutex);
			if (_start)
			{
				start = std::move(_start);
				break;
			}
			_condition.wait_for(lock, std::chrono::milliseconds(20));
		}
		SDL_PumpEvents(); // Initialization and all display APIs stay on the SDL main thread.
		if (std::chrono::steady_clock::now() > deadline)
		{
			error = "Launcher did not send a start command";
			return false;
		}
	}
	if (!start)
		return false;
	const auto renderMode = item(start.get(), "renderMode");
	const auto hostedScale = item(start.get(), "hostedScale");
	const std::string mode = renderMode ? str(start.get(), "renderMode") : "window";
	const auto scale = hostedScale ? WINPR_JSON_GetNumberValue(hostedScale) : 0.0;
	if ((renderMode && !WINPR_JSON_IsString(renderMode)) || (mode != "window" && mode != "hosted") ||
	    (hostedScale && (mode != "hosted" || !WINPR_JSON_IsNumber(hostedScale) ||
	                     !std::isfinite(scale) || scale < 0.5 || scale > 8.0)))
	{
		error = "Invalid start command";
		return false;
	}
	if (mode == "hosted")
	{
		/* No port, no session: falling back to a window nobody asked for would be worse. */
		if (!SdlHostedSurfaces::instance().adoptInheritedPort())
		{
			error = "Hosted rendering was requested but the launcher's surface port is missing";
			return false;
		}
		SdlHosted::setOutput(&SdlHostedSurfaces::instance());
		SdlHosted::setRequest(&SdlLauncher::hostedRequest);
		SdlHostedSurfaces::holdActivity();
		SdlHosted::setInitialScale(static_cast<float>(scale));
		SdlHosted::enable(true);
	}
	auto args = item(start.get(), "arguments");
	auto selections = item(start.get(), "displaySelections");
	auto secrets = item(start.get(), "tlsSecretsFile");
	if (!WINPR_JSON_IsArray(args) || !WINPR_JSON_IsArray(selections) ||
	    WINPR_JSON_GetArraySize(args) > 256 ||
	    (secrets && (!tlsKeylogSupported || !WINPR_JSON_IsString(secrets))))
	{
		error = "Invalid start command";
		return false;
	}
	if (secrets)
	{
		const auto path = WINPR_JSON_GetStringValue(secrets);
		if (!path || !validTlsSecretsFile(path))
		{
			error = "Invalid TLS secrets file";
			return false;
		}
		_tlsSecretsFile = path;
	}
	for (size_t i = 0; i < WINPR_JSON_GetArraySize(args); i++)
	{
		auto value = WINPR_JSON_GetStringValue(WINPR_JSON_GetArrayItem(args, i));
		if (!value || strlen(value) > 8192 || !allowedArgument(value))
		{
			error = "Unsupported or unsafe launcher argument";
			return false;
		}
		arguments.emplace_back(value);
	}
	const auto current = displays(nullptr); // Resolve again immediately before connection.
	std::vector<UINT32> selected;
	std::vector<SdlMonitorSelection> savedSelections;
	std::string monitorArg, scaleArg;
	for (size_t i = 0; i < WINPR_JSON_GetArraySize(selections); i++)
	{
		auto selection = WINPR_JSON_GetArrayItem(selections, i);
		const auto uuid = str(selection, "uuid");
		auto match = current.end();
		size_t count = 0;
		for (auto it = current.begin(); it != current.end(); ++it)
			if (!uuid.empty() && strcasecmp(it->first.c_str(), uuid.c_str()) == 0)
			{
				match = it;
				count++;
			}
		if (count != 1 ||
		    std::find(selected.begin(), selected.end(), match->second) != selected.end())
		{
			error =
			    "Selected display is unavailable or ambiguous. Reselect displays in the launcher.";
			return false;
		}
		const auto id = match->second;
		SdlMonitorSelection saved{ uuid, std::nullopt };
		selected.push_back(id);
		if (!monitorArg.empty())
			monitorArg += ",";
		monitorArg += std::to_string(id);
		auto desktop = item(selection, "desktopScale"), device = item(selection, "deviceScale");
		if (desktop || device)
		{
			const double d = desktop ? WINPR_JSON_GetNumberValue(desktop) : 100;
			const double v = device ? WINPR_JSON_GetNumberValue(device) : 100;
			if (d < 100 || d > 500 || std::floor(d) != d || (v != 100 && v != 140 && v != 180))
			{
				error = "Unsupported per-monitor scale";
				return false;
			}
			saved.scale =
			    SdlMonitorScaleOverride{ id, static_cast<UINT32>(d), static_cast<UINT32>(v) };
			if (!scaleArg.empty())
				scaleArg += ",";
			scaleArg += std::to_string(id) + "=" + std::to_string(static_cast<int>(d)) + "/" +
			            std::to_string(static_cast<int>(v));
		}
		savedSelections.push_back(std::move(saved));
	}
	if (!monitorArg.empty())
		arguments.push_back("/monitors:" + monitorArg);
	if (!scaleArg.empty())
	{
		for (const auto& arg : arguments)
		{
			std::string option = arg;
			std::transform(option.begin(), option.end(), option.begin(),
			               [](unsigned char c) { return std::tolower(c); });
			const auto begin = option.find_first_not_of("/+-");
			if (begin != std::string::npos && option.compare(begin, 5, "scale") == 0)
			{
				error = "Global and per-monitor scaling cannot be combined";
				return false;
			}
		}
		arguments.push_back("/sdl-monitor-scale:" + scaleArg);
	}
	_displaySelections = std::move(savedSelections);
	return true;
}
bool SdlLauncher::refreshDisplaySelection(SdlContext& sdl)
{
	if (_displaySelections.empty())
		return true;
	const auto mapped = sdl_resolve_monitor_selection(_displaySelections, displays(nullptr),
	                                                  SDL_GetPrimaryDisplay());
	return sdl.setHotplugMonitorSelection(mapped.ids, mapped.scales);
}
bool SdlLauncher::applyTlsSecretsFile(rdpSettings* settings, std::string& error) const
{
	if (_tlsSecretsFile.empty())
		return true;
	if (!validTlsSecretsFile(_tlsSecretsFile) ||
	    !freerdp_settings_set_string(settings, FreeRDP_TlsSecretsFile, _tlsSecretsFile.c_str()))
	{
		error = "Cannot configure TLS secrets file";
		return false;
	}
	return true;
}
bool SdlLauncher::authenticate(char** username, char** password, char** domain,
                               rdp_auth_reason reason, bool rejected)
{
	if (_cancelled)
		return false;
	if (!rejected && _credentialsRead && *username && *password)
		return true;
	auto event = message("auth_request");
	number(event.get(), "reason", reason);
	boolean(event.get(), "rejected", rejected);
	text(event.get(), "target", freerdp_settings_get_server_name(_context->settings));
	text(event.get(), "username", *username);
	text(event.get(), "domain", *domain);
	auto response = request(std::move(event), "auth_response");
	if (!response || !WINPR_JSON_IsTrue(item(response.get(), "accepted")))
	{
		cancel();
		return false;
	}
	const auto u = str(response.get(), "username"), d = str(response.get(), "domain");
	auto secret = WINPR_JSON_GetStringValue(item(response.get(), "password"));
	if (!secret || u.empty())
		return false;
	auto nextU = _strdup(u.c_str()), nextD = _strdup(d.c_str()), nextP = _strdup(secret);
	if (!nextU || !nextD || !nextP)
	{
		free(nextU);
		free(nextD);
		free(nextP);
		return false;
	}
	if (*password)
		SecureZeroMemory(*password, strlen(*password));
	free(*username);
	free(*domain);
	free(*password);
	*username = nextU;
	*domain = nextD;
	*password = nextP;
	SecureZeroMemory(const_cast<char*>(secret), strlen(secret));
	_credentialsRead = true;
	return true;
}
DWORD SdlLauncher::certificate(const char* host, UINT16 port, const char* commonName,
                               const char* subject, const char* issuer, const char* fingerprint,
                               const char* oldSubject, const char* oldIssuer,
                               const char* oldFingerprint, DWORD flags)
{
	auto event = message("certificate_request");
	text(event.get(), "kind", oldFingerprint ? "changed" : "unknown");
	text(event.get(), "host", host);
	number(event.get(), "port", port);
	text(event.get(), "commonName", commonName);
	text(event.get(), "subject", subject);
	text(event.get(), "issuer", issuer);
	text(event.get(), "fingerprint", thumbprint(fingerprint, flags).c_str());
	if (oldFingerprint)
	{
		text(event.get(), "oldSubject", oldSubject);
		text(event.get(), "oldIssuer", oldIssuer);
		text(event.get(), "oldFingerprint", thumbprint(oldFingerprint, flags).c_str());
	}
	auto response = request(std::move(event), "certificate_response");
	if (!response)
		return 0;
	const auto decision = str(response.get(), "decision");
	if (decision == "accept_permanently")
		return 1;
	if (decision == "accept_once")
		return 2;
	return 0;
}
SSIZE_T SdlLauncher::retry(size_t current, const char* module)
{
	const auto settings = _context->settings;
	const auto max = freerdp_settings_get_uint32(settings, FreeRDP_AutoReconnectMaxRetries);
	if (_cancelled || !freerdp_settings_get_bool(settings, FreeRDP_AutoReconnectionEnabled) ||
	    (max > 0 && current >= max))
		return -1;
	const auto delay = freerdp_settings_get_uint32(settings, FreeRDP_TcpConnectTimeout);
	_retryCount = current + 1;
	auto event = message("retry");
	text(event.get(), "module", module);
	number(event.get(), "attempt", current + 1);
	number(event.get(), "maxAttempts", max);
	number(event.get(), "delayMs", delay);
	std::ignore = send(std::move(event));
	return static_cast<SSIZE_T>(delay);
}
void SdlLauncher::state(const char* phase)
{
	_connected = strcmp(phase, "connected") == 0;
	if (!_connected)
		_screenRefresh = false;
	if (strcmp(phase, "connected") == 0)
	{
		_hadConnected = true;
		_retryCount = 0;
	}
	auto event = message("state");
	text(event.get(), "phase", phase);
	std::ignore = send(std::move(event));
}
bool SdlLauncher::isAuthenticationError(UINT32 error)
{
	switch (error)
	{
		case FREERDP_ERROR_AUTHENTICATION_FAILED:
		case FREERDP_ERROR_CONNECT_LOGON_FAILURE:
		case FREERDP_ERROR_CONNECT_WRONG_PASSWORD:
		case FREERDP_ERROR_CONNECT_ACCESS_DENIED:
		case FREERDP_ERROR_CONNECT_NO_OR_MISSING_CREDENTIALS:
		case FREERDP_ERROR_CONNECT_CLIENT_REVOKED:
		case FREERDP_ERROR_CONNECT_ACCOUNT_RESTRICTION:
		case FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT:
		case FREERDP_ERROR_CONNECT_ACCOUNT_EXPIRED:
			return true;
		default:
			return false;
	}
}
void SdlLauncher::terminal(const char* outcome, int code, const std::string& detail)
{
	if (_terminal.exchange(true))
		return;
	auto event = message("ended");
	text(event.get(), "outcome", outcome);
	const auto lastError = freerdp_get_last_error(_context);
	number(event.get(), "errorCode",
	       lastError != FREERDP_ERROR_SUCCESS
	           ? lastError
	           : ((code < 0 || code == sdl::error::CONN_FAILED) ? FREERDP_ERROR_CONNECT_FAILED : FREERDP_ERROR_SUCCESS));
	number(event.get(), "errorInfo", freerdp_error_info(_context->instance));
	boolean(event.get(), "hadConnected", _hadConnected);
	text(event.get(), "detail", detail.c_str());
	std::ignore = send(std::move(event));
}
void SdlLauncher::setupFailed(const std::string& detail)
{
	terminal("initial_failure", -1, detail);
}
void SdlLauncher::ended(int exitCode, const std::string& detail)
{
	const char* outcome = "client_error";
	const auto info = freerdp_error_info(_context->instance);
	if (_cancelled || exitCode == sdl::error::CONNECT_CANCELLED)
		outcome = "cancelled";
	else if (exitCode == sdl::error::LOGOFF || exitCode == sdl::error::DISCONNECT_BY_USER ||
	         info == ERRINFO_LOGOFF_BY_USER)
		outcome = "remote_logoff";
	else if (!_hadConnected)
		outcome = isAuthenticationError(freerdp_get_last_error(_context)) ? "authentication_failed"
		                                                                  : "initial_failure";
	else if (isAuthenticationError(freerdp_get_last_error(_context)))
		outcome = "authentication_failed";
	else if (_retryCount > 0)
		outcome = "retries_exhausted";
	else if (exitCode >= 0)
		outcome = "disconnected";
	terminal(outcome, exitCode, detail);
}
/* Bridge reader thread. Layouts are applied on the SDL main thread by serviceHosted(). */
bool SdlLauncher::hostedLayout(WINPR_JSON* event)
{
	auto read = [&](const char* key, double& value) {
		const auto found = item(event, key);
		value = found ? WINPR_JSON_GetNumberValue(found) : 0.0;
		return found && WINPR_JSON_IsNumber(found) && std::isfinite(value);
	};
	double window = 0, width = 0, height = 0, scale = 0;
	if (!read("windowId", window) || !read("width", width) || !read("height", height) ||
	    !read("scale", scale) || window < 1 || window > UINT32_MAX || std::floor(window) != window)
		return false;
	const SdlHosted::Layout pixels = { static_cast<int>(std::lround(width * scale)),
		                               static_cast<int>(std::lround(height * scale)),
		                               static_cast<float>(scale) };
	if (width < 1 || height < 1 || width > 16384 || height > 16384 || !SdlHosted::valid(pixels))
		return false;
	const auto fullscreen = item(event, "fullscreen");
	if (fullscreen && !WINPR_JSON_IsBool(fullscreen))
		return false;
	const auto desktopScale = item(event, "desktopScale");
	const auto percent = desktopScale ? WINPR_JSON_GetNumberValue(desktopScale) : 0.0;
	if (desktopScale && (!WINPR_JSON_IsNumber(desktopScale) || !std::isfinite(percent) ||
	                     percent < 100 || percent > 500 || std::floor(percent) != percent))
		return false;
	if (!SdlHosted::enabled())
		return true; // Not a hosted session: nothing to lay out.
	{
		std::lock_guard lock(_mutex);
		/* Only the newest layout of a window matters, but a fullscreen state it replaces
		 * without restating still has to arrive. */
		int state = fullscreen ? (WINPR_JSON_IsTrue(fullscreen) ? 1 : 0) : -1;
		int remoteScale = static_cast<int>(percent);
		_hostedLayouts.erase(std::remove_if(_hostedLayouts.begin(), _hostedLayouts.end(),
		                                    [&](const auto& queued) {
			                                    if (queued.window != static_cast<uint32_t>(window))
				                                    return false;
			                                    if (state < 0)
				                                    state = queued.fullscreen;
			                                    if (remoteScale == 0)
				                                    remoteScale = queued.desktopScale;
			                                    return true;
		                                    }),
		                     _hostedLayouts.end());
		_hostedLayouts.push_back({ static_cast<uint32_t>(window), static_cast<int>(std::lround(width)),
		                           static_cast<int>(std::lround(height)), static_cast<float>(scale),
		                           state, remoteScale });
	}
	SDL_Event wake = {}; // The main loop may be waiting for events.
	wake.type = SDL_EVENT_USER_UPDATE;
	std::ignore = SDL_PushEvent(&wake);
	return true;
}
/* Bridge reader thread. Applied on the SDL main thread by serviceHosted(). */
bool SdlLauncher::hostedOcclusion(WINPR_JSON* event)
{
	const auto window = item(event, "windowId");
	const auto visible = item(event, "visible");
	const auto id = window ? WINPR_JSON_GetNumberValue(window) : 0.0;
	if (!window || !WINPR_JSON_IsNumber(window) || !visible || !WINPR_JSON_IsBool(visible) ||
	    !std::isfinite(id) || id < 1 || id > UINT32_MAX || std::floor(id) != id)
		return false;
	if (!SdlHosted::enabled())
		return true; // Not a hosted session: SDL reports what the window server shows.
	{
		std::lock_guard lock(_mutex);
		_hostedVisibility.emplace_back(static_cast<uint32_t>(id), WINPR_JSON_IsTrue(visible));
	}
	SDL_Event wake = {};
	wake.type = SDL_EVENT_USER_UPDATE;
	std::ignore = SDL_PushEvent(&wake);
	return true;
}
/* SDL main thread. The session asks for what only the launcher can do to its window. */
void SdlLauncher::hostedRequest(SDL_WindowID window, const char* action)
{
	auto bridge = active();
	if (!bridge || !SdlHosted::layout(window))
		return;
	auto event = bridge->message("hosted_request");
	number(event.get(), "windowId", window);
	WINPR_JSON_AddStringToObject(event.get(), "action", action);
	std::ignore = bridge->send(std::move(event));
}
/* Bridge reader thread. Events are built on the SDL main thread by serviceHosted(), where the
 * window's coordinate space and SDL's modifier state may be touched. */
bool SdlLauncher::hostedInput(WINPR_JSON* event)
{
	auto read = [&](const char* key, bool required, double low, double high, double& value) {
		const auto found = item(event, key);
		if (!found)
			return !required;
		value = WINPR_JSON_GetNumberValue(found);
		return WINPR_JSON_IsNumber(found) && std::isfinite(value) && value >= low && value <= high;
	};
	auto flag = [&](const char* key, bool& value) {
		const auto found = item(event, key);
		value = WINPR_JSON_IsTrue(found);
		return !found || WINPR_JSON_IsBool(found);
	};
	SdlHostedInput::Message message;
	message.action = str(event, "action");
	const bool key = message.action == "key", move = message.action == "mouse_move",
	           button = message.action == "mouse_button", wheel = message.action == "wheel";
	double window = 0, keyCode = 0, flags = 0, x = 0, y = 0, dx = 0, dy = 0, index = 0, clicks = 1;
	constexpr double span = 1e6;
	if (!(key || move || button || wheel) || !read("windowId", true, 1, UINT32_MAX, window) ||
	    !read("keyCode", key, 0, 0xffff, keyCode) || !read("flags", false, 0, 4294967295.0, flags) ||
	    !read("x", move || button || wheel, -span, span, x) ||
	    !read("y", move || button || wheel, -span, span, y) || !read("dx", wheel, -span, span, dx) ||
	    !read("dy", wheel, -span, span, dy) || !read("button", button, 1, 5, index) ||
	    !read("clicks", false, 1, 255, clicks) || !flag("down", message.down) ||
	    !flag("repeat", message.repeat))
		return false;
	if (!SdlHosted::enabled())
		return true; // Not a hosted session: input comes from SDL.
	message.window = static_cast<SDL_WindowID>(window);
	message.keyCode = static_cast<int>(keyCode);
	message.flags = static_cast<uint64_t>(flags);
	message.x = static_cast<float>(x);
	message.y = static_cast<float>(y);
	message.dx = static_cast<float>(dx);
	message.dy = static_cast<float>(dy);
	message.button = static_cast<int>(index);
	message.clicks = static_cast<int>(clicks);
	{
		std::lock_guard lock(_mutex);
		if (_hostedInputs.size() >= 4096)
			return true; // The main thread is stuck; dropping beats growing without bound.
		_hostedInputs.push_back(std::move(message));
	}
	SDL_Event wake = {};
	wake.type = SDL_EVENT_USER_UPDATE;
	std::ignore = SDL_PushEvent(&wake);
	return true;
}
bool SdlLauncher::hostedFocus(WINPR_JSON* event)
{
	const auto focused = item(event, "focused");
	if (!focused || !WINPR_JSON_IsBool(focused))
		return false;
	if (!SdlHosted::enabled())
		return true;
	{
		std::lock_guard lock(_mutex);
		if (WINPR_JSON_IsTrue(focused))
			_hostedFocused = true;
		else
			_hostedRelease = true;
	}
	SDL_Event wake = {};
	wake.type = SDL_EVENT_USER_UPDATE;
	std::ignore = SDL_PushEvent(&wake);
	return true;
}
/* SDL main thread. A hosted window is hidden, so SDL cannot show a cursor over it: the launcher
 * does, in its own window. */
void SdlLauncher::hostedCursor(const char* kind, const BYTE* bgra, UINT32 width, UINT32 height,
                               UINT32 hotX, UINT32 hotY)
{
	if (!SdlHosted::enabled())
		return;
	const std::string name = kind;
	auto event = message("cursor");
	text(event.get(), "kind", kind);
	if (name == "image")
	{
		/* Remote pixels, straight alpha. Anything unusable falls back to the arrow. */
		std::string png;
		if (bgra && width >= 1 && width <= 512 && height >= 1 && height <= 512)
			png = thumbnailPNG(std::vector<BYTE>(bgra, bgra + 4ull * width * height), width, height,
			                   true);
		if (png.empty())
			return hostedCursor("default");
		text(event.get(), "pngBase64", png.c_str());
		number(event.get(), "width", width);
		number(event.get(), "height", height);
		number(event.get(), "hotX", std::min(hotX, width - 1));
		number(event.get(), "hotY", std::min(hotY, height - 1));
	}
	else if (name == _hostedCursorKind)
		return; // The arrow or no cursor, again.
	_hostedCursorKind = name;
	std::ignore = send(std::move(event));
}
void SdlLauncher::hostedWarp(SDL_WindowID window, float x, float y)
{
	if (!SdlHosted::enabled())
		return;
	auto event = message("pointer_warp");
	number(event.get(), "windowId", window);
	WINPR_JSON_AddNumberToObject(event.get(), "x", static_cast<double>(x));
	WINPR_JSON_AddNumberToObject(event.get(), "y", static_cast<double>(y));
	std::ignore = send(std::move(event));
}
void SdlLauncher::releaseHostedInput()
{
	for (auto& event : _hostedInput.releaseAll())
		std::ignore = SDL_PushEvent(&event);
	SDL_SetModState(SDL_KMOD_NONE);
}
void SdlLauncher::serviceHosted(uint32_t primary)
{
	if (!SdlHosted::enabled())
		return;
	if (SdlHostedSurfaces::instance().dead())
	{
		releaseHostedInput();
		cancel(); // The launcher is gone; same as losing the bridge.
		return;
	}
	std::vector<SdlHostedInput::Message> inputs;
	bool release = false, focused = false;
	{
		std::lock_guard lock(_mutex);
		inputs.swap(_hostedInputs);
		std::swap(release, _hostedRelease);
		std::swap(focused, _hostedFocused);
	}
	/* Before any input of this round: what the user copied on the Mac while away is announced
	 * to the server before a paste typed right after returning. */
	if (focused)
		SdlHostedSurfaces::noteFocusGained();
	for (auto& input : inputs)
	{
		auto window = SDL_GetWindowFromID(input.window);
		auto renderer = window ? SDL_GetRenderer(window) : nullptr;
		if (!renderer || !SdlHosted::layout(input.window))
			continue; // Not a session window, or already gone.
		/* The message is in window pixels. The client converts SDL window coordinates to pixels
		 * with this renderer, so the exact inverse here lands on the pixel that was meant,
		 * whatever backing scale the hidden window itself has. */
		float x = 0, y = 0, ox = 0, oy = 0;
		if (!SDL_RenderCoordinatesToWindow(renderer, input.x, input.y, &x, &y) ||
		    !SDL_RenderCoordinatesToWindow(renderer, 0, 0, &ox, &oy))
			continue;
		if (input.action == "mouse_move")
		{
			float rx = 0, ry = 0;
			if (SDL_RenderCoordinatesToWindow(renderer, input.dx, input.dy, &rx, &ry))
			{
				input.dx = rx - ox;
				input.dy = ry - oy;
			}
		}
		input.x = x;
		input.y = y;
		if (auto event = _hostedInput.event(input))
		{
			if (input.action == "key")
				SDL_SetModState(_hostedInput.mods());
			std::ignore = SDL_PushEvent(&*event);
		}
	}
	if (release)
		releaseHostedInput();
	std::vector<HostedLayout> layouts;
	{
		std::lock_guard lock(_mutex);
		layouts.swap(_hostedLayouts);
	}
	for (const auto& layout : layouts)
	{
		auto window = SDL_GetWindowFromID(layout.window);
		if (!window || !SdlHosted::layout(layout.window))
			continue; // Not a session window, or already gone.
		const SdlHosted::Layout pixels = { static_cast<int>(std::lround(layout.width * layout.scale)),
			                               static_cast<int>(std::lround(layout.height * layout.scale)),
			                               layout.scale };
		if (!SdlHosted::setLayout(layout.window, pixels))
			continue;
		/* The launcher's window is on a display that wants another remote scale. The monitor
		 * layout sent for the resize below carries it. */
		if (layout.desktopScale != 0 && _context && _context->settings)
		{
			auto settings = _context->settings;
			const auto mask = freerdp_settings_get_uint64(settings, FreeRDP_MonitorOverrideFlags);
			std::ignore = freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor,
			                                          static_cast<UINT32>(layout.desktopScale));
			std::ignore = freerdp_settings_set_uint64(settings, FreeRDP_MonitorOverrideFlags,
			                                          mask | FREERDP_MONITOR_OVERRIDE_DESKTOP_SCALE);
		}
		/* The hidden window follows in points so that code reading its logical size agrees;
		 * the pixel-size event runs the same resize path as a window the user resized. */
		std::ignore = SDL_SetWindowSize(window, layout.width, layout.height);
		SdlHosted::keepOnDisplay(window);
		SDL_Event resized = {};
		resized.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
		resized.window.windowID = layout.window;
		resized.window.data1 = pixels.width;
		resized.window.data2 = pixels.height;
		std::ignore = SDL_PushEvent(&resized);
		/* The launcher's window entered or left fullscreen. The hidden window never does, so
		 * the event SDL would have sent for it is made here; the connection bar follows it. */
		if (layout.fullscreen >= 0 && SdlHosted::setFullscreen(layout.window, layout.fullscreen != 0))
		{
			SDL_Event state = {};
			state.type = layout.fullscreen != 0 ? SDL_EVENT_WINDOW_ENTER_FULLSCREEN
			                                    : SDL_EVENT_WINDOW_LEAVE_FULLSCREEN;
			state.window.windowID = layout.window;
			std::ignore = SDL_PushEvent(&state);
		}
	}
	std::vector<std::pair<uint32_t, bool>> visibility;
	{
		std::lock_guard lock(_mutex);
		visibility.swap(_hostedVisibility);
	}
	for (const auto& [id, visible] : visibility)
	{
		if (!SdlHosted::layout(id) || SdlHosted::visible(id) == visible)
			continue; // Not a session window, or nothing changed.
		SdlHosted::setVisible(id, visible);
		/* The same events a shown SDL window gets: hiding the last visible window pauses the
		 * server's output, showing one resumes it and repaints. */
		SDL_Event state = {};
		state.type = visible ? SDL_EVENT_WINDOW_EXPOSED : SDL_EVENT_WINDOW_HIDDEN;
		state.window.windowID = id;
		std::ignore = SDL_PushEvent(&state);
	}
	/* Announce windows that appeared or changed, and those that went away. */
	const auto current = SdlHosted::layouts();
	for (const auto& [id, layout] : current)
	{
		/* The display the hidden window was placed on is the display the launcher's window
		 * belongs to: the session's monitor layout is built from it. */
		const auto window = SDL_GetWindowFromID(id);
		/* A window standing for one display names that display even while SDL briefly
		 * places it elsewhere, as when the display goes away before its window does. */
		auto display = SdlHosted::anchoredDisplay(id);
		if (display == 0)
			display = window ? SDL_GetDisplayForWindow(window) : 0;
		const std::array<int, 5> state = { layout.width, layout.height,
			                               static_cast<int>(std::lround(layout.scale * 1000)),
			                               static_cast<int>(display), id == primary ? 1 : 0 };
		auto& announced = _hostedAnnounced[id];
		if (announced == state)
			continue;
		announced = state;
		auto event = message("hosted_window");
		number(event.get(), "windowId", id);
		number(event.get(), "width", layout.width);
		number(event.get(), "height", layout.height);
		WINPR_JSON_AddNumberToObject(event.get(), "scale", static_cast<double>(layout.scale));
		for (const auto& [uuid, displayID] : displays(nullptr))
		{
			if (displayID == display && !uuid.empty())
				text(event.get(), "displayUUID", uuid.c_str());
		}
		WINPR_JSON_AddBoolToObject(event.get(), "primary", id == primary);
		std::ignore = send(std::move(event));
	}
	for (auto it = _hostedAnnounced.begin(); it != _hostedAnnounced.end();)
	{
		if (current.count(it->first) != 0)
		{
			++it;
			continue;
		}
		auto event = message("hosted_window_closed");
		number(event.get(), "windowId", it->first);
		std::ignore = send(std::move(event));
		it = _hostedAnnounced.erase(it);
	}
}
void SdlLauncher::serviceFocus()
{
	if (_rememberWindowSize && _geometryWindow)
	{
		if (auto window = SDL_GetWindowFromID(_geometryWindow)) observeWindowGeometry(window, 0);
	}
	if (!_focus.exchange(false))
		return;
	activateAccessorySession();
	int count = 0;
	auto windows = SDL_GetWindows(&count);
	for (int i = 0; windows && i < count; i++)
	{
		if (focusRestoresWindow(SDL_GetWindowFlags(windows[i])))
			std::ignore = SdlHosted::restore(windows[i]);
		std::ignore = SdlHosted::raise(windows[i]);
	}
	SDL_free(windows);
}

void SdlLauncher::configureWindowGeometry(SDL_Window* window)
{
	if (!_rememberWindowSize || !window || freerdp_settings_get_bool(_context->settings, FreeRDP_UseMultimon))
		return;
	_geometryWindow = SDL_GetWindowID(window);
	const auto previous = _windowGeometry.normalSize();
	_windowGeometry.initialize(window, SdlWindowGeometry::valid(previous) ? previous : _restoreWindowSize);
	_reportedWindowSize = {};
}

void SdlLauncher::observeWindowGeometry(SDL_Window* window, Uint32 type)
{
	if (!_rememberWindowSize || !window || SDL_GetWindowID(window) != _geometryWindow ||
	    freerdp_settings_get_bool(_context->settings, FreeRDP_UseMultimon)) return;
	const auto size = _windowGeometry.observe(window, type);
	if (!_connected || !size || (size->x == _reportedWindowSize.x && size->y == _reportedWindowSize.y)) return;
	auto event = message("window_geometry");
	auto dimensions = WINPR_JSON_AddObjectToObject(event.get(), "windowSize");
	number(dimensions, "width", size->x); number(dimensions, "height", size->y);
	std::lock_guard lock(_mutex);
	if (_closing || _terminal) return;
	_reportedWindowSize = *size;
	_windowGeometryPending = std::move(event); // bounded latest-value queue while dragging
	_condition.notify_all();
}


bool SdlLauncher::sendPerformance(Json event) {
    std::lock_guard lock(_mutex);
    if(_closing || _terminal || !_performanceAvailable) return false;
    _performancePending=std::move(event); _condition.notify_all(); return true;
}
void SdlLauncher::requestPerformanceOverlay(bool visible) {
    if(!_performanceAvailable) return;
    if(visible) _performanceMask.fetch_or(3U); else _performanceMask.fetch_and(~2U);
    auto event=message("performance_overlay_requested");
    WINPR_JSON_AddBoolToObject(event.get(),"performanceOverlayVisible",visible);
    std::ignore=send(std::move(event));
}
void SdlLauncher::requestPerformanceDetails() {
    if(_performanceAvailable) std::ignore=send(message("performance_details_requested"));
}
