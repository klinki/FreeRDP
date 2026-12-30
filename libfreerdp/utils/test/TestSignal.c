/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Signal cleanup handler test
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

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>

#include <freerdp/utils/signal.h>

/* What a real handler does: it takes a lock the interrupted thread may hold. */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static LONG s_called[4] = WINPR_C_ARRAY_INIT;

static void cleanup(WINPR_ATTR_UNUSED int signum, WINPR_ATTR_UNUSED const char* signame,
                    void* context)
{
	LONG* called = context;

	/* in the signal handler the interrupted thread never lets go, so do not wait forever */
	for (size_t x = 0; x < 1000; x++)
	{
		if (pthread_mutex_trylock(&s_lock) == 0)
		{
			(void)InterlockedIncrement(called);
			(void)pthread_mutex_unlock(&s_lock);
			return;
		}
		Sleep(1);
	}
}

static LONG calls(size_t x)
{
	return InterlockedCompareExchange(&s_called[x], 0, 0);
}

int TestSignal(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (freerdp_handle_signals() != 0)
		return -1;

	for (size_t x = 0; x < ARRAYSIZE(s_called); x++)
	{
		if (!freerdp_add_signal_cleanup_handler(&s_called[x], cleanup))
			return -2;
	}

	/* the others stay registered, the last one too */
	if (!freerdp_del_signal_cleanup_handler(&s_called[1], cleanup))
		return -3;

	(void)pthread_mutex_lock(&s_lock);
	errno = 1234;
	(void)raise(SIGTERM);
	const int error = errno;
	(void)pthread_mutex_unlock(&s_lock);
	if (error != 1234)
	{
		(void)fprintf(stderr, "the signal changed errno to %d\n", error);
		return -4;
	}

	for (size_t x = 0; x < 5000; x++)
	{
		if ((calls(0) > 0) && (calls(2) > 0) && (calls(3) > 0))
			break;
		Sleep(1);
	}
	for (size_t x = 0; x < ARRAYSIZE(s_called); x++)
	{
		const LONG expect = (x == 1) ? 0 : 1;
		if (calls(x) != expect)
		{
			(void)fprintf(stderr,
			              "handler %" PRIuz " ran %" PRId32 " times, expected %" PRId32 "\n", x,
			              calls(x), expect);
			return -5;
		}
	}
	return 0;
}
