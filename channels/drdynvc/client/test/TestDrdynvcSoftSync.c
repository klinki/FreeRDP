/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Dynamic Virtual Channel negotiation tests: capabilities and Soft-Sync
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

#include <freerdp/config.h>

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/client.h>
#include <freerdp/multitransport.h>

/* The tunnel is played by this test, so the plugin is built into it with other names. */
WINPR_ATTR_NODISCARD
static FreeRDP_MultitransportTunnelState test_get_tunnel_state(rdpContext* context,
                                                               UINT32 tunnelType);
WINPR_ATTR_NODISCARD
static BOOL test_send_dvc(rdpContext* context, UINT32 tunnelType, const BYTE* data, size_t length);
WINPR_ATTR_NODISCARD
static BOOL test_set_dvc_callbacks(rdpContext* context,
                                   const FreeRDP_MultitransportDvcCallbacks* callbacks,
                                   void* custom);

#define freerdp_multitransport_get_tunnel_state test_get_tunnel_state
#define freerdp_multitransport_send_dvc test_send_dvc
#define freerdp_multitransport_set_dvc_callbacks test_set_dvc_callbacks
#define drdynvc_VirtualChannelEntryEx test_drdynvc_VirtualChannelEntryEx

#include "../drdynvc_main.c"

#define TEST_LISTENER_NAME "test"
#define TEST_OPEN_HANDLE 1
#define TEST_CHANNEL_ID 5
#define MAX_RECORDS 4096

typedef enum
{
	SENT_DATA_TCP,
	SENT_DATA_TUNNEL,
	SENT_SOFT_SYNC_RESPONSE
} TestRecord;

typedef struct
{
	rdpContext* context;
	PCHANNEL_INIT_EVENT_EX_FN initEvent;
	PCHANNEL_OPEN_EVENT_EX_FN openEvent;
	LPVOID userParam;
	IWTSVirtualChannel* channel;
	UINT16 capabilitiesVersion;
	BOOL refuseResponse; /* the Soft-Sync Response cannot be sent */

	/* what was sent, in that order */
	CRITICAL_SECTION lock;
	TestRecord records[MAX_RECORDS];
	size_t count;

	LONG stop;
	LONG written;
} TestCtx;

static TestCtx g_ctx;
static int g_initHandle = 0;

static void record(TestRecord what)
{
	EnterCriticalSection(&g_ctx.lock);
	if (g_ctx.count < MAX_RECORDS)
		g_ctx.records[g_ctx.count++] = what;
	LeaveCriticalSection(&g_ctx.lock);
}

static FreeRDP_MultitransportTunnelState
test_get_tunnel_state(WINPR_ATTR_UNUSED rdpContext* context, UINT32 tunnelType)
{
	return (tunnelType == TUNNELTYPE_UDPFECR) ? FREERDP_MULTITRANSPORT_TUNNEL_READY
	                                          : FREERDP_MULTITRANSPORT_TUNNEL_NONE;
}

static BOOL test_send_dvc(WINPR_ATTR_UNUSED rdpContext* context,
                          WINPR_ATTR_UNUSED UINT32 tunnelType, WINPR_ATTR_UNUSED const BYTE* data,
                          WINPR_ATTR_UNUSED size_t length)
{
	record(SENT_DATA_TUNNEL);
	return TRUE;
}

static BOOL
test_set_dvc_callbacks(WINPR_ATTR_UNUSED rdpContext* context,
                       WINPR_ATTR_UNUSED const FreeRDP_MultitransportDvcCallbacks* callbacks,
                       WINPR_ATTR_UNUSED void* custom)
{
	return TRUE;
}

static UINT VCAPITYPE test_init_ex(LPVOID lpUserParam, WINPR_ATTR_UNUSED LPVOID clientContext,
                                   WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                   WINPR_ATTR_UNUSED PCHANNEL_DEF pChannel,
                                   WINPR_ATTR_UNUSED INT channelCount,
                                   WINPR_ATTR_UNUSED ULONG versionRequested,
                                   PCHANNEL_INIT_EVENT_EX_FN pChannelInitEventProcEx)
{
	g_ctx.userParam = lpUserParam;
	g_ctx.initEvent = pChannelInitEventProcEx;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_open_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle, LPDWORD pOpenHandle,
                                   WINPR_ATTR_UNUSED PCHAR pChannelName,
                                   PCHANNEL_OPEN_EVENT_EX_FN pChannelOpenEventProcEx)
{
	*pOpenHandle = TEST_OPEN_HANDLE;
	g_ctx.openEvent = pChannelOpenEventProcEx;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_close_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                    WINPR_ATTR_UNUSED DWORD openHandle)
{
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_write_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle, DWORD openHandle,
                                    LPVOID pData, ULONG dataLength, LPVOID pUserData)
{
	const BYTE* data = pData;
	switch ((dataLength > 0) ? (data[0] >> 4) : 0)
	{
		case CAPABILITY_REQUEST_PDU:
			if (dataLength == 4)
				g_ctx.capabilitiesVersion = (UINT16)(data[2] | (data[3] << 8));
			break;
		case SOFT_SYNC_RESPONSE_PDU:
			if (g_ctx.refuseResponse)
				return CHANNEL_RC_NO_MEMORY;
			/* time for a writer on another thread to get in before and after */
			Sleep(50);
			record(SENT_SOFT_SYNC_RESPONSE);
			Sleep(50);
			break;
		case DATA_PDU:
			record(SENT_DATA_TCP);
			break;
		default:
			break;
	}
	g_ctx.openEvent(g_ctx.userParam, openHandle, CHANNEL_EVENT_WRITE_COMPLETE, pUserData, 0, 0, 0);
	return CHANNEL_RC_OK;
}

static UINT test_dvc_on_data_received(WINPR_ATTR_UNUSED IWTSVirtualChannelCallback* pCallback,
                                      WINPR_ATTR_UNUSED wStream* data)
{
	return CHANNEL_RC_OK;
}

static UINT test_dvc_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	free(pChannelCallback);
	return CHANNEL_RC_OK;
}

static UINT test_on_new_channel_connection(WINPR_ATTR_UNUSED IWTSListenerCallback* pListener,
                                           IWTSVirtualChannel* pChannel,
                                           WINPR_ATTR_UNUSED BYTE* Data, BOOL* pbAccept,
                                           IWTSVirtualChannelCallback** ppCallback)
{
	IWTSVirtualChannelCallback* callback = calloc(1, sizeof(IWTSVirtualChannelCallback));
	if (!callback)
		return CHANNEL_RC_NO_MEMORY;

	callback->OnDataReceived = test_dvc_on_data_received;
	callback->OnClose = test_dvc_on_close;
	g_ctx.channel = pChannel;
	*pbAccept = TRUE;
	*ppCallback = callback;
	return CHANNEL_RC_OK;
}

static IWTSListenerCallback g_listener = { test_on_new_channel_connection, nullptr };

static void receive(const BYTE* pdu, size_t length)
{
	BYTE copy[64] = WINPR_C_ARRAY_INIT;
	WINPR_ASSERT(length <= sizeof(copy));
	memcpy(copy, pdu, length);
	g_ctx.openEvent(g_ctx.userParam, TEST_OPEN_HANDLE, CHANNEL_EVENT_DATA_RECEIVED, copy,
	                (UINT32)length, (UINT32)length, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST);
}

static BOOL ctx_init(void)
{
	memset(&g_ctx, 0, sizeof(g_ctx));
	if (!InitializeCriticalSectionEx(&g_ctx.lock, 0, 0))
		return FALSE;

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);
	g_ctx.context = freerdp_client_context_new(&entry);
	if (!g_ctx.context)
		return FALSE;

	/* process PDUs on the calling thread instead of the channel worker thread */
	rdpSettings* settings = g_ctx.context->settings;
	if (!freerdp_settings_set_bool(settings, FreeRDP_SynchronousDynamicChannels, TRUE))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags,
	                                 TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP))
		return FALSE;

	CHANNEL_ENTRY_POINTS_FREERDP_EX entryPoints = WINPR_C_ARRAY_INIT;
	entryPoints.cbSize = sizeof(entryPoints);
	entryPoints.protocolVersion = VIRTUAL_CHANNEL_VERSION_WIN2000;
	entryPoints.pVirtualChannelInitEx = test_init_ex;
	entryPoints.pVirtualChannelOpenEx = test_open_ex;
	entryPoints.pVirtualChannelCloseEx = test_close_ex;
	entryPoints.pVirtualChannelWriteEx = test_write_ex;
	entryPoints.MagicNumber = FREERDP_CHANNEL_MAGIC_NUMBER;
	entryPoints.context = g_ctx.context;
	if (!test_drdynvc_VirtualChannelEntryEx((PCHANNEL_ENTRY_POINTS_EX)&entryPoints, &g_initHandle))
		return FALSE;

	g_ctx.initEvent(g_ctx.userParam, &g_initHandle, CHANNEL_EVENT_INITIALIZED, nullptr, 0);
	g_ctx.initEvent(g_ctx.userParam, &g_initHandle, CHANNEL_EVENT_CONNECTED, nullptr, 0);

	const drdynvcPlugin* drdynvc = g_ctx.userParam;
	IWTSVirtualChannelManager* mgr = drdynvc->channel_mgr;
	return mgr && g_ctx.openEvent &&
	       (mgr->CreateListener(mgr, TEST_LISTENER_NAME, 0, &g_listener, nullptr) == CHANNEL_RC_OK);
}

static void ctx_free(void)
{
	if (g_ctx.initEvent)
	{
		g_ctx.initEvent(g_ctx.userParam, &g_initHandle, CHANNEL_EVENT_DISCONNECTED, nullptr, 0);
		g_ctx.initEvent(g_ctx.userParam, &g_initHandle, CHANNEL_EVENT_TERMINATED, nullptr, 0);
	}
	freerdp_client_context_free(g_ctx.context);
	DeleteCriticalSection(&g_ctx.lock);
}

static BOOL open_channel(void)
{
	const BYTE pdu[] = { CREATE_REQUEST_PDU << 4, TEST_CHANNEL_ID, 't', 'e', 's', 't', 0 };
	receive(pdu, sizeof(pdu));
	return g_ctx.channel != nullptr;
}

/* The server moves the channel to the reliable tunnel. */
static void receive_soft_sync_request(void)
{
	const BYTE pdu[] = { SOFT_SYNC_REQUEST_PDU << 4,
		                 0,
		                 18, /* Length */
		                 0,
		                 0,
		                 0,
		                 SOFT_SYNC_TCP_FLUSHED | SOFT_SYNC_CHANNEL_LIST_PRESENT,
		                 0,
		                 1, /* NumberOfTunnels */
		                 0,
		                 TUNNELTYPE_UDPFECR,
		                 0,
		                 0,
		                 0,
		                 1, /* NumberOfDVCs */
		                 0,
		                 TEST_CHANNEL_ID,
		                 0,
		                 0,
		                 0 };
	receive(pdu, sizeof(pdu));
}

static BOOL write_message(void)
{
	const BYTE message[4] = { 1, 2, 3, 4 };
	return g_ctx.channel->Write(g_ctx.channel, sizeof(message), message, nullptr) == CHANNEL_RC_OK;
}

static DWORD WINAPI writer_thread(WINPR_ATTR_UNUSED LPVOID arg)
{
	while (InterlockedCompareExchange(&g_ctx.stop, 0, 0) == 0)
	{
		if (!write_message())
			return 1;
		(void)InterlockedIncrement(&g_ctx.written);
		Sleep(1);
	}
	return 0;
}

static BOOL wait_for_messages(LONG count)
{
	const LONG want = InterlockedCompareExchange(&g_ctx.written, 0, 0) + count;
	for (size_t x = 0; x < 5000; x++)
	{
		if (InterlockedCompareExchange(&g_ctx.written, 0, 0) >= want)
			return TRUE;
		Sleep(1);
	}
	return FALSE;
}

/* ---------------------------------------------------------------------------------------- */

/* [MS-RDPEDYC] 3.2.5.3.2: another thread writes to the channel all the time. What it writes takes
 * TCP up to the Soft-Sync Response and the tunnel from there on. */
static BOOL response_separates_tcp_from_tunnel(void)
{
	if (!open_channel())
		return FALSE;

	HANDLE thread = CreateThread(nullptr, 0, writer_thread, nullptr, 0, nullptr);
	if (!thread)
		return FALSE;
	BOOL rc = wait_for_messages(3);
	receive_soft_sync_request();
	rc = wait_for_messages(3) && rc;
	(void)InterlockedExchange(&g_ctx.stop, 1);
	(void)WaitForSingleObject(thread, INFINITE);
	(void)CloseHandle(thread);
	if (!rc)
		return FALSE;

	size_t early = 0;
	size_t late = 0;
	size_t tcp = 0;
	size_t tunnel = 0;
	BOOL responded = FALSE;
	for (size_t x = 0; x < g_ctx.count; x++)
	{
		switch (g_ctx.records[x])
		{
			case SENT_SOFT_SYNC_RESPONSE:
				responded = TRUE;
				break;
			case SENT_DATA_TCP:
				tcp++;
				if (responded)
					late++;
				break;
			case SENT_DATA_TUNNEL:
			default:
				tunnel++;
				if (!responded)
					early++;
				break;
		}
	}
	if (!responded || (early != 0) || (late != 0) || (tcp == 0) || (tunnel == 0))
	{
		(void)fprintf(stderr,
		              "response %d, %" PRIuz " messages on TCP, %" PRIuz
		              " of them after the response, %" PRIuz " on the tunnel, %" PRIuz
		              " of them before it\n",
		              responded, tcp, late, tunnel, early);
		return FALSE;
	}
	return TRUE;
}

/* Without the response the server does not read the channel on the tunnel. */
static BOOL channel_stays_on_tcp_without_a_response(void)
{
	if (!open_channel())
		return FALSE;
	g_ctx.refuseResponse = TRUE;
	receive_soft_sync_request();
	return write_message() && (g_ctx.count == 1) && (g_ctx.records[0] == SENT_DATA_TCP);
}

/* The version in the answer is one that exists. */
static BOOL capabilities_version_is_limited(void)
{
	const UINT16 offered[] = { 1, 2, 3, 4, 0xFFFF };
	const UINT16 answered[] = { 1, 2, 3, 3, 3 };
	for (size_t x = 0; x < ARRAYSIZE(offered); x++)
	{
		const BYTE pdu[12] = { CAPABILITY_REQUEST_PDU << 4, 0, (BYTE)(offered[x] & 0xFF),
			                   (BYTE)(offered[x] >> 8) };
		g_ctx.capabilitiesVersion = 0;
		receive(pdu, sizeof(pdu));
		if (g_ctx.capabilitiesVersion != answered[x])
		{
			(void)fprintf(stderr, "version %" PRIu16 " answered with %" PRIu16 "\n", offered[x],
			              g_ctx.capabilitiesVersion);
			return FALSE;
		}
	}
	return TRUE;
}

typedef struct
{
	const char* name;
	BOOL (*fn)(void);
} TestCase;

static const TestCase cases[] = {
	{ "response_separates_tcp_from_tunnel", response_separates_tcp_from_tunnel },
	{ "channel_stays_on_tcp_without_a_response", channel_stays_on_tcp_without_a_response },
	{ "capabilities_version_is_limited", capabilities_version_is_limited },
};

int TestDrdynvcSoftSync(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = 0;
	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		const BOOL ok = ctx_init() && cases[x].fn();
		(void)printf("%s %s\n", ok ? "ok    " : "FAILED", cases[x].name);
		if (!ok)
			rc = -1;
		ctx_free();
	}
	return rc;
}
