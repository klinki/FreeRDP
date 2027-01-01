/**
 * WinPR: Windows Portable Runtime
 * CloseHandle on a thread that ends at the same time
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

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

/* The test needs the thread to end at an exact point of CloseHandle, so it builds thread.c with
 * these functions replaced. Threads of other tests in this program are not affected. */
static DWORD test_wait(HANDLE handle, DWORD timeout);
static int test_detach(pthread_t id);
static void test_before_detach(void);
static void test_free(void* memory);

#define WaitForSingleObject(handle, timeout) test_wait((handle), (timeout))
#define pthread_detach(id) (test_before_detach(), test_detach(id))
#define free(memory) test_free(memory)
#include "../thread.c"
#undef WaitForSingleObject
#undef pthread_detach
#undef free

typedef enum
{
	END_NEVER,         /* the hooks do nothing */
	END_AFTER_WAIT,    /* CloseHandle saw a running thread, but did not act on it yet */
	END_BEFORE_DETACH, /* CloseHandle gave the object to the thread */
	END_AFTER_CLOSE    /* an ordinary detached thread */
} test_point;

static test_point s_point = END_NEVER;
static HANDLE s_go = nullptr;
static WINPR_THREAD* s_thread = nullptr;
static pthread_t s_id;
static LONG s_started = 0;
static LONG s_ended = 0;
static LONG s_freed = 0;
static LONG s_detached = 0;
static LONG s_wrong_id = 0;

static LONG get(LONG* value)
{
	return InterlockedCompareExchange(value, 0, 0);
}

static BOOL wait_for(LONG* value)
{
	for (size_t x = 0; x < 5000; x++)
	{
		if (get(value) != 0)
			return TRUE;
		Sleep(1);
	}
	return FALSE;
}

/* Lets the thread run to its very end */
static void end_thread(void)
{
	(void)SetEvent(s_go);
	(void)wait_for(&s_ended);
	Sleep(50);
}

static DWORD test_wait(HANDLE handle, DWORD timeout)
{
	const DWORD rc = WaitForSingleObject(handle, timeout);
	if ((s_point == END_AFTER_WAIT) && (handle == s_thread) && (timeout == 0))
		end_thread();
	return rc;
}

static void test_before_detach(void)
{
	if (s_point == END_BEFORE_DETACH)
		end_thread();
}

static int test_detach(pthread_t id)
{
	if (s_point == END_NEVER)
		return pthread_detach(id);

	(void)InterlockedIncrement(&s_detached);
	if (!pthread_equal(id, s_id))
	{
		(void)InterlockedIncrement(&s_wrong_id);
		return 0;
	}
	return pthread_detach(id);
}

static void test_free(void* memory)
{
	if ((s_point != END_NEVER) && (memory == s_thread))
	{
		/* Keep the memory, so that a second time is noticed. Its content is gone. */
		if (InterlockedIncrement(&s_freed) == 1)
			memset(memory, 0, sizeof(WINPR_THREAD));
		return;
	}
	free(memory);
}

static void thread_ended(WINPR_ATTR_UNUSED void* value)
{
	(void)InterlockedExchange(&s_ended, 1);
}

static DWORD WINAPI test_thread(LPVOID arg)
{
	pthread_key_t* key = arg;
	s_id = pthread_self();
	/* runs after everything WinPR does in the thread */
	(void)pthread_setspecific(*key, key);
	(void)InterlockedExchange(&s_started, 1);
	(void)WaitForSingleObject(s_go, INFINITE);
	return 0;
}

static BOOL test_close(const char* name, test_point point, BOOL detach)
{
	BOOL rc = FALSE;
	pthread_key_t key;

	(void)InterlockedExchange(&s_started, 0);
	(void)InterlockedExchange(&s_ended, 0);
	(void)InterlockedExchange(&s_freed, 0);
	(void)InterlockedExchange(&s_detached, 0);
	(void)InterlockedExchange(&s_wrong_id, 0);
	if (pthread_key_create(&key, thread_ended) != 0)
		return FALSE;
	s_go = CreateEventA(nullptr, TRUE, FALSE, nullptr);
	if (!s_go)
		goto fail;

	s_thread = (WINPR_THREAD*)CreateThread(nullptr, 0, test_thread, &key, 0, nullptr);
	if (!s_thread)
		goto fail;
	(void)wait_for(&s_started);
	s_point = point;
	(void)CloseHandle((HANDLE)s_thread);
	if (point == END_AFTER_CLOSE)
		end_thread();

	{
		const BOOL ended = wait_for(&s_ended);
		const LONG freed = get(&s_freed);
		const LONG detached = get(&s_detached);
		const LONG wrong = get(&s_wrong_id);
		rc = ended && (freed == 1) && (detached == (detach ? 1 : 0)) && (wrong == 0);
		(void)printf("%s: %s, thread ended %d, freed %" PRId32 " times, detached %" PRId32
		             " times, %" PRId32 " times with a wrong id\n",
		             name, rc ? "ok" : "FAILED", ended, freed, detached, wrong);
	}
	s_point = END_NEVER;
	free(s_thread);

fail:
	s_thread = nullptr;
	if (s_go)
		(void)CloseHandle(s_go);
	s_go = nullptr;
	(void)pthread_key_delete(key);
	return rc;
}

static DWORD WINAPI short_thread(LPVOID arg)
{
	const size_t count = (size_t)arg;
	for (volatile size_t x = 0; x < count; x++)
		;
	return 0;
}

/* Different timing each time, for the sanitizers */
static BOOL test_many(void)
{
	for (size_t x = 0; x < 5000; x++)
	{
		HANDLE thread =
		    CreateThread(nullptr, 0, short_thread, (void*)((x * 37) % 4000), 0, nullptr);
		if (!thread)
			return FALSE;
		(void)CloseHandle(thread);
	}
	return TRUE;
}

int TestThreadCloseHandle(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	BOOL rc = test_close("ends before the handle is given up", END_AFTER_WAIT, FALSE);
	rc = test_close("ends before it is detached", END_BEFORE_DETACH, TRUE) && rc;
	rc = test_close("ends after the handle is closed", END_AFTER_CLOSE, TRUE) && rc;
	rc = test_many() && rc;
	return rc ? 0 : -1;
}
