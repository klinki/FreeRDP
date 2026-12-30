/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client launcher argument filter tests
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

#include "../sdl_launcher_arguments.hpp"

#include <iostream>
#include <memory>
#include <vector>

#include <freerdp/channels/rdp2tcp.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/freerdp.h>
#include <freerdp/settings.h>
#include <winpr/wlog.h>

namespace
{
	using Settings = std::unique_ptr<rdpSettings, decltype(&freerdp_settings_free)>;

	Settings parse(const std::vector<std::string>& arguments)
	{
		Settings settings(freerdp_settings_new(0), freerdp_settings_free);
		std::vector<std::string> copy{ "sdl-freerdp" };
		copy.insert(copy.end(), arguments.begin(), arguments.end());
		std::vector<char*> argv;
		argv.reserve(copy.size());
		for (auto& argument : copy)
			argv.push_back(argument.data());
		// Most combinations of option and value are invalid. Only what they set matters.
		if (settings)
			std::ignore = freerdp_client_settings_parse_command_line(
			    settings.get(), static_cast<int>(argv.size()), argv.data(), FALSE);
		return settings;
	}

	constexpr FreeRDP_Settings_Keys_String secretStrings[] = {
		FreeRDP_Password,        FreeRDP_PasswordHash,
		FreeRDP_GatewayPassword, FreeRDP_GatewayAccessToken,
		FreeRDP_GatewayHostname, FreeRDP_EndpointFedAuthToken,
		FreeRDP_CertificateName, FreeRDP_CertificateAcceptedFingerprints,
		FreeRDP_TlsSecretsFile,  FreeRDP_SspiModule,
		FreeRDP_RDP2TCPArgs,     FreeRDP_ProxyHostname,
		FreeRDP_ProxyPassword,   FreeRDP_RemoteAssistancePassword
	};
	constexpr FreeRDP_Settings_Keys_Bool secretBools[] = {
		FreeRDP_GatewayEnabled,        FreeRDP_IgnoreCertificate,
		FreeRDP_AutoAcceptCertificate, FreeRDP_AutoDenyCertificate,
		FreeRDP_CredentialsFromStdin,  FreeRDP_UseCommonStdioCallbacks,
		FreeRDP_RemoteCredentialGuard, FreeRDP_RestrictedAdminModeRequired,
		FreeRDP_SmartcardLogon,        FreeRDP_AuthenticationOnly,
		FreeRDP_AadSecurity,           FreeRDP_ExtSecurity,
		FreeRDP_RemoteAssistanceMode,  FreeRDP_DisableCredentialsDelegation
	};

	// Name of the first setting that a launcher must not reach, or nullptr
	const char* leaked(rdpSettings* settings, const rdpSettings* defaults)
	{
		for (const auto key : secretStrings)
		{
			const auto value = freerdp_settings_get_string(settings, key);
			const auto expected = freerdp_settings_get_string(defaults, key);
			if (std::string(value ? value : "") != (expected ? expected : ""))
				return freerdp_settings_get_name_for_key(key);
		}
		for (const auto key : secretBools)
		{
			if (freerdp_settings_get_bool(settings, key) !=
			    freerdp_settings_get_bool(defaults, key))
				return freerdp_settings_get_name_for_key(key);
		}
		if (freerdp_static_channel_collection_find(settings, RDP2TCP_DVC_CHANNEL_NAME))
			return "rdp2tcp channel";
		return nullptr;
	}

	// Every option and alias the filter allows, with values that some option gives a meaning to
	bool allowedOptionsAreHarmless(size_t& tested)
	{
		const char* values[] = { "x",
			                     "p:secret",
			                     "g:host,p:secret",
			                     "ext:on",
			                     "aad:on",
			                     "ignore",
			                     "secrets-file:/tmp/x",
			                     "rdp2tcp,/tmp/x",
			                     "http://host:8080",
			                     "0123456789abcdef0123456789abcdef" };
		const auto defaults = parse({ "/v:host" });
		if (!defaults || leaked(defaults.get(), defaults.get()))
			return false;

		std::vector<std::string> names;
		const char* option = nullptr;
		const char* alias = nullptr;
		for (size_t x = 0; sdl_launcher_option(x, &option, &alias); x++)
		{
			names.emplace_back(option);
			if (alias && *alias)
				names.emplace_back(alias);
		}

		bool success = true;
		const auto check = [&](const std::vector<std::string>& arguments)
		{
			for (const auto& argument : arguments)
			{
				if (!sdlLauncherAllowsArgument(argument))
					return;
			}
			tested++;
			const auto settings = parse(arguments);
			const auto name = settings ? leaked(settings.get(), defaults.get()) : "out of memory";
			if (name)
			{
				std::cerr << "launcher may pass";
				for (const auto& argument : arguments)
					std::cerr << " " << argument;
				std::cerr << ", which sets " << name << std::endl;
				success = false;
			}
		};
		for (const auto& name : names)
		{
			for (const auto value : values)
				check({ "/v:host", "/" + name + ":" + value });
			for (const std::string sigil : { "/", "+", "-" })
				check({ "/v:host", sigil + name });
			// the other syntax, where the value is an argument of its own
			for (const std::string sigil : { "--", "--enable-" })
				check({ "--w", "+800", sigil + name, "/tmp/x" });
			check({ "--w", "+800", "--disable-" + name });
		}
		return success;
	}

	bool expect(const char* argument, bool allowed)
	{
		if (sdlLauncherAllowsArgument(argument) == allowed)
			return true;
		std::cerr << argument << " should be " << (allowed ? "allowed" : "blocked") << std::endl;
		return false;
	}
}

int main()
{
	// invalid combinations log an error each
	std::ignore = WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);

	bool success = true;
	for (const auto argument : { "",
	                             "x",
	                             "host.rdp",
	                             "/",
	                             "--",
	                             "/p:secret",
	                             "/P:secret",
	                             "-p",
	                             "--password",
	                             "/gp:secret",
	                             "/g:host",
	                             "/gw:host",
	                             "/GW:host",
	                             "/gateway:g:host",
	                             "/pth:hash",
	                             "/pass-the-hash:hash",
	                             "--enable-pass-the-hash",
	                             "--enable-from-stdin",
	                             "--disable-credentials-delegation",
	                             "/restricted-admin",
	                             "/restrictedAdmin",
	                             "/remoteGuard",
	                             "/endpointfedauth:token",
	                             "/sspi-module:/tmp/x",
	                             "/rdp2tcp:/tmp/x",
	                             "/vc:rdp2tcp,/tmp/x",
	                             "/vc:RDP2TCP,/tmp/x",
	                             "/cert:ignore",
	                             "/sec:ext",
	                             "/sec:nla,ext:on",
	                             "/sec:aad:on",
	                             "/tls:secrets-file:/tmp/x",
	                             "/tls-secrets-file:/tmp/x",
	                             "/launcher-fd:3",
	                             "/launcher-anything",
	                             "/monitors:1",
	                             "/?",
	                             "/help",
	                             "/proxy:http://host" })
		success = expect(argument, false) && success;

	for (const auto argument : { "/v:host",
	                             "/u:user",
	                             "/d:domain",
	                             "/size:1920x1080",
	                             "/w:1920",
	                             "/h:1080",
	                             "/f",
	                             "+f",
	                             "-wallpaper",
	                             "+clipboard",
	                             "/clipboard",
	                             "/drive:home,/home",
	                             "/sound",
	                             "/audio",
	                             "/microphone",
	                             "/mic",
	                             "/gfx:AVC444",
	                             "/network:auto",
	                             "/sec:nla",
	                             "/sec:tls:off",
	                             "/tls:seclevel:2",
	                             "/admin",
	                             "/console",
	                             "/title:Text",
	                             "/t:password",
	                             "/multimon",
	                             "/dynamic-resolution",
	                             "+multitransport",
	                             "/multitransport:off",
	                             "/vc:rail",
	                             "/dvc:echo",
	                             "/sdl-refresh-menu",
	                             "/kbd:layout:0x409",
	                             "/timeout:9000",
	                             "/shell:rdp2tcp.exe",
	                             "/scale-desktop:200" })
		success = expect(argument, true) && success;

	size_t tested = 0;
	success = allowedOptionsAreHarmless(tested) && success;
	if (tested < 1000)
	{
		std::cerr << "only " << tested << " combinations were allowed and tested" << std::endl;
		success = false;
	}
	return success ? 0 : 1;
}
