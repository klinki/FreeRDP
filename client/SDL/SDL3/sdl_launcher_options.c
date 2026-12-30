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

#include <winpr/wtypes.h>

#include "sdl_launcher_options.h"

/* The table only compiles as C, hence this file. */
#include "../../common/cmdline.h"

bool sdl_launcher_option(size_t index, const char** name, const char** alias)
{
	if ((index >= ARRAYSIZE(global_cmd_args)) || !global_cmd_args[index].Name)
		return false;
	*name = global_cmd_args[index].Name;
	*alias = global_cmd_args[index].Alias;
	return true;
}
