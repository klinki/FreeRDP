/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client access to the command line options for the launcher filter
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

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/** The names of a command line option of the client library.
	 *
	 *  @param index The number of the option, starting at 0
	 *  @param name  Set to the name of the option
	 *  @param alias Set to the other name of the option, nullptr if there is none
	 *  @return false if there is no option with this number
	 */
	bool sdl_launcher_option(size_t index, const char** name, const char** alias);

#ifdef __cplusplus
}
#endif
