/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client filter for the arguments a launcher passes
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

#pragma once

#include <algorithm>
#include <cctype>
#include <string>

#include "sdl_launcher_options.h"

/* This header does not depend on macOS, so its test runs on every platform. */

inline std::string sdlLauncherLowerCase(std::string text)
{
	std::transform(text.begin(), text.end(), text.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return text;
}

/* Options have aliases, /gw is /g for example. Takes them from the table of the parser, so that a
 * new alias can not get around the filter. */
inline std::string sdlLauncherOptionName(const std::string& key)
{
	const char* option = nullptr;
	const char* alias = nullptr;
	for (size_t x = 0; sdl_launcher_option(x, &option, &alias); x++)
	{
		const auto name = sdlLauncherLowerCase(option);
		if ((key == name) || (alias && (key == sdlLauncherLowerCase(alias))))
			return name;
	}
	return key;
}

/* Password and bridge overrides are never accepted as FreeRDP arguments in managed mode. */
inline bool sdlLauncherAllowsArgument(const std::string& value)
{
	if (value.empty() || (value.front() != '/' && value.front() != '+' && value.front() != '-'))
		return false; // No .rdp files, response files, positional paths, or embedded credentials.
	const auto begin = value.find_first_not_of("/+-");
	if (begin == std::string::npos)
		return false;
	const auto separator = value.find_first_of(":=", begin);
	auto key = sdlLauncherLowerCase(value.substr(begin, separator - begin));
	const auto options = separator == std::string::npos
	                         ? std::string()
	                         : sdlLauncherLowerCase(value.substr(separator + 1));

	// --enable-<option> and --disable-<option> are the same option
	for (const std::string prefix : { "enable-", "disable-" })
	{
		if (key.compare(0, prefix.size(), prefix) == 0)
		{
			key.erase(0, prefix.size());
			break;
		}
	}
	const auto name = sdlLauncherOptionName(key);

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
		                      "remoteguard",
		                      "endpointfedauth",
		                      "sspi-module",
		                      "rdp2tcp",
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
	{
		if ((key == entry) || (name == entry))
			return false;
	}

	if ((name == "sec" &&
	     (options.find("ext") != std::string::npos || options.find("aad") != std::string::npos)) ||
	    (name == "tls" && options.find("secrets") != std::string::npos))
		return false;
	// loads the channel that /rdp2tcp starts a program with
	if (name == "vc" && options.find("rdp2tcp") != std::string::npos)
		return false;
	return key.rfind("launcher", 0) != 0;
}
