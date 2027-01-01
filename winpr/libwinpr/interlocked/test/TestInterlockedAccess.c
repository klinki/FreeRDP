#include <stdio.h>
#include <winpr/crt.h>
#include <winpr/windows.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

/* Every thread passes a number of its own on and takes the one that was there. No matter how they
 * interleave, none of the numbers may get lost or show up twice. */
#define EXCHANGE_THREADS 4
#define EXCHANGE_COUNT 100000

static LONG s_exchange = 0;
static LONG s_running = 0;

static DWORD WINAPI exchange_thread(LPVOID arg)
{
	LONG* number = arg;

	(void)InterlockedIncrement(&s_running);
	while (InterlockedCompareExchange(&s_running, 0, 0) < EXCHANGE_THREADS)
		;
	for (size_t x = 0; x < EXCHANGE_COUNT; x++)
		*number = InterlockedExchange(&s_exchange, *number);
	return 0;
}

static BOOL test_concurrent_exchange(void)
{
	BOOL rc = TRUE;
	HANDLE threads[EXCHANGE_THREADS] = WINPR_C_ARRAY_INIT;
	LONG numbers[EXCHANGE_THREADS] = WINPR_C_ARRAY_INIT;
	UINT32 seen = 0;

	for (size_t x = 0; x < EXCHANGE_THREADS; x++)
	{
		numbers[x] = (LONG)x + 1;
		threads[x] = CreateThread(nullptr, 0, exchange_thread, &numbers[x], 0, nullptr);
		if (!threads[x])
		{
			rc = FALSE;
			/* the others wait for this one */
			(void)InterlockedIncrement(&s_running);
		}
	}
	for (size_t x = 0; x < EXCHANGE_THREADS; x++)
	{
		if (!threads[x])
			continue;
		(void)WaitForSingleObject(threads[x], INFINITE);
		(void)CloseHandle(threads[x]);
	}

	for (size_t x = 0; x < EXCHANGE_THREADS; x++)
		seen |= 1u << numbers[x];
	seen |= 1u << s_exchange;
	if (seen != (1u << (EXCHANGE_THREADS + 1)) - 1)
	{
		printf("InterlockedExchange failure: numbers got lost, seen 0x%02" PRIX32 "\n", seen);
		rc = FALSE;
	}
	return rc;
}

int TestInterlockedAccess(int argc, char* argv[])
{
	if (!test_concurrent_exchange())
		return -1;

	LONG* Addend = nullptr;
	LONG* Target = nullptr;
	LONG oldValue = 0;
	LONG* Destination = nullptr;
	LONGLONG oldValue64 = 0;
	LONGLONG* Destination64 = nullptr;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	/* InterlockedIncrement */

	Addend = winpr_aligned_calloc(1, sizeof(LONG), sizeof(LONG));
	if (!Addend)
	{
		printf("Failed to allocate memory\n");
		return -1;
	}

	*Addend = 0;

	for (int index = 0; index < 10; index++)
		InterlockedIncrement(Addend);

	if (*Addend != 10)
	{
		printf("InterlockedIncrement failure: Actual: %" PRId32 ", Expected: 10\n", *Addend);
		return -1;
	}

	/* InterlockedDecrement */

	for (int index = 0; index < 10; index++)
		(void)InterlockedDecrement(Addend);

	if (*Addend != 0)
	{
		printf("InterlockedDecrement failure: Actual: %" PRId32 ", Expected: 0\n", *Addend);
		return -1;
	}

	/* InterlockedExchange */

	Target = winpr_aligned_calloc(1, sizeof(LONG), sizeof(LONG));

	if (!Target)
	{
		printf("Failed to allocate memory\n");
		return -1;
	}

	*Target = 0xAA;

	oldValue = InterlockedExchange(Target, 0xFF);

	if (oldValue != 0xAA)
	{
		printf("InterlockedExchange failure: Actual: 0x%08" PRIX32 ", Expected: 0xAA\n", oldValue);
		return -1;
	}

	if (*Target != 0xFF)
	{
		printf("InterlockedExchange failure: Actual: 0x%08" PRIX32 ", Expected: 0xFF\n", *Target);
		return -1;
	}

	/* InterlockedExchangeAdd */

	*Addend = 25;

	oldValue = InterlockedExchangeAdd(Addend, 100);

	if (oldValue != 25)
	{
		printf("InterlockedExchangeAdd failure: Actual: %" PRId32 ", Expected: 25\n", oldValue);
		return -1;
	}

	if (*Addend != 125)
	{
		printf("InterlockedExchangeAdd failure: Actual: %" PRId32 ", Expected: 125\n", *Addend);
		return -1;
	}

	/* InterlockedCompareExchange (*Destination == Comparand) */

	Destination = winpr_aligned_calloc(1, sizeof(LONG), sizeof(LONG));
	if (!Destination)
	{
		printf("Failed to allocate memory\n");
		return -1;
	}

	*Destination = (LONG)0xAABBCCDDL;

	oldValue = InterlockedCompareExchange(Destination, (LONG)0xCCDDEEFFL, (LONG)0xAABBCCDDL);

	if (oldValue != (LONG)0xAABBCCDDL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%08" PRIX32
		       ", Expected: 0xAABBCCDD\n",
		       oldValue);
		return -1;
	}

	if ((*Destination) != (LONG)0xCCDDEEFFL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%08" PRIX32
		       ", Expected: 0xCCDDEEFF\n",
		       *Destination);
		return -1;
	}

	/* InterlockedCompareExchange (*Destination != Comparand) */

	*Destination = (LONG)0xAABBCCDDL;

	oldValue = InterlockedCompareExchange(Destination, -857870593L, 0x66778899L);

	if (oldValue != (LONG)0xAABBCCDDL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%08" PRIX32
		       ", Expected: 0xAABBCCDD\n",
		       oldValue);
		return -1;
	}

	if ((*Destination) != (LONG)0xAABBCCDDL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%08" PRIX32
		       ", Expected: 0xAABBCCDD\n",
		       *Destination);
		return -1;
	}

	/* InterlockedCompareExchange64 (*Destination == Comparand) */

	Destination64 = winpr_aligned_calloc(1, sizeof(LONGLONG), sizeof(LONGLONG));
	if (!Destination64)
	{
		printf("Failed to allocate memory\n");
		return -1;
	}

	*Destination64 = 0x66778899AABBCCDD;

	oldValue64 =
	    InterlockedCompareExchange64(Destination64, 0x0899AABBCCDDEEFFLL, 0x66778899AABBCCDD);

	if (oldValue64 != 0x66778899AABBCCDD)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%016" PRIX64
		       ", Expected: 0x66778899AABBCCDD\n",
		       oldValue64);
		return -1;
	}

	if ((*Destination64) != 0x0899AABBCCDDEEFFLL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%016" PRIX64
		       ", Expected: 0x0899AABBCCDDEEFFLL\n",
		       *Destination64);
		return -1;
	}

	/* InterlockedCompareExchange64 (*Destination != Comparand) */

	*Destination64 = 0x66778899AABBCCDDLL;

	oldValue64 = InterlockedCompareExchange64(Destination64, 0x0899AABBCCDDEEFFLL, 12345);

	if (oldValue64 != 0x66778899AABBCCDDLL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%016" PRIX64
		       ", Expected: 0x66778899AABBCCDD\n",
		       oldValue64);
		return -1;
	}

	if (*Destination64 != 0x66778899AABBCCDDLL)
	{
		printf("InterlockedCompareExchange failure: Actual: 0x%016" PRIX64
		       ", Expected: 0x66778899AABBCCDD\n",
		       *Destination64);
		return -1;
	}

	winpr_aligned_free(Addend);
	winpr_aligned_free(Target);
	winpr_aligned_free(Destination);
	winpr_aligned_free(Destination64);

	return 0;
}
