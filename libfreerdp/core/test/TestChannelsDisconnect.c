/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Disconnecting static channels while drdynvc still delivers data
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

#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/client.h>
#include <freerdp/client/drdynvc.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/freerdp.h>
#include <freerdp/svc.h>

#include "../client.h"
#include "../mcs.h"
#include "../rdp.h"

/* Two channels: "static" gets data and frees what it needs for that when it is disconnected, like
 * cliprdr and rail. "drdynvc" passes data for it on from its own thread until it is disconnected,
 * like the real one does for a static channel on a UDP tunnel. */
#define TEST_CHANNEL_NAME "static"
#define TEST_CHANNEL_ID 1004

typedef struct
{
	const char* name;
	CHANNEL_ENTRY_POINTS_FREERDP_EX entry;
	CHANNEL_DEF def;
	void* initHandle;
	DWORD openHandle;
	DrdynvcClientContext drdynvc;
	HANDLE thread;
	LONG stop;
	LONG received;
	LONG disconnected;
	LONG late; /* data received after the disconnect */
	size_t disconnects;
} test_plugin;

static test_plugin s_static = { .name = TEST_CHANNEL_NAME };
static test_plugin s_drdynvc = { .name = DRDYNVC_SVC_CHANNEL_NAME };

static LONG get(LONG* value)
{
	return InterlockedCompareExchange(value, 0, 0);
}

static DWORD WINAPI drdynvc_thread(LPVOID arg)
{
	freerdp* instance = arg;
	const BYTE data[16] = WINPR_C_ARRAY_INIT;

	while (get(&s_drdynvc.stop) == 0)
	{
		if (!freerdp_channels_data(instance, TEST_CHANNEL_ID, data, sizeof(data),
		                           CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, sizeof(data)))
			return 1;
	}
	return 0;
}

static VOID VCAPITYPE open_event(LPVOID lpUserParam, WINPR_ATTR_UNUSED DWORD openHandle, UINT event,
                                 WINPR_ATTR_UNUSED LPVOID pData, WINPR_ATTR_UNUSED UINT32 length,
                                 WINPR_ATTR_UNUSED UINT32 totalLength,
                                 WINPR_ATTR_UNUSED UINT32 dataFlags)
{
	test_plugin* plugin = lpUserParam;
	if (event != CHANNEL_EVENT_DATA_RECEIVED)
		return;
	(void)InterlockedIncrement(&plugin->received);
	if (get(&plugin->disconnected) != 0)
		(void)InterlockedIncrement(&plugin->late);
}

static VOID VCAPITYPE init_event(LPVOID lpUserParam, LPVOID pInitHandle, UINT event,
                                 WINPR_ATTR_UNUSED LPVOID pData, WINPR_ATTR_UNUSED UINT dataLength)
{
	test_plugin* plugin = lpUserParam;

	switch (event)
	{
		case CHANNEL_EVENT_CONNECTED:
			if (plugin->entry.pVirtualChannelOpenEx(pInitHandle, &plugin->openHandle,
			                                        plugin->def.name, open_event) != CHANNEL_RC_OK)
				(void)fprintf(stderr, "failed to open %s\n", plugin->name);
			break;

		case CHANNEL_EVENT_DISCONNECTED:
			plugin->disconnects++;
			if (plugin->thread)
			{
				(void)InterlockedExchange(&plugin->stop, 1);
				(void)WaitForSingleObject(plugin->thread, INFINITE);
				(void)CloseHandle(plugin->thread);
				plugin->thread = nullptr;
			}
			(void)InterlockedExchange(&plugin->disconnected, 1);
			/* whoever still sends gets the time to do it */
			Sleep(50);
			break;

		default:
			break;
	}
}

static BOOL plugin_entry(test_plugin* plugin, PCHANNEL_ENTRY_POINTS_EX pEntryPoints,
                         PVOID pInitHandle)
{
	CopyMemory(&plugin->entry, pEntryPoints, sizeof(plugin->entry));
	plugin->initHandle = pInitHandle;
	(void)strncpy(plugin->def.name, plugin->name, sizeof(plugin->def.name) - 1);
	return plugin->entry.pVirtualChannelInitEx(plugin, &plugin->drdynvc, pInitHandle, &plugin->def,
	                                           1, VIRTUAL_CHANNEL_VERSION_WIN2000,
	                                           init_event) == CHANNEL_RC_OK;
}

static BOOL VCAPITYPE static_entry(PCHANNEL_ENTRY_POINTS_EX pEntryPoints, PVOID pInitHandle)
{
	return plugin_entry(&s_static, pEntryPoints, pInitHandle);
}

static BOOL VCAPITYPE drdynvc_entry(PCHANNEL_ENTRY_POINTS_EX pEntryPoints, PVOID pInitHandle)
{
	return plugin_entry(&s_drdynvc, pEntryPoints, pInitHandle);
}

int TestChannelsDisconnect(int argc, char* argv[])
{
	int rc = -1;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return -1;

	freerdp* instance = context->instance;
	rdpChannels* channels = context->channels;
	if (!freerdp_settings_set_string(context->settings, FreeRDP_ServerHostname, "localhost"))
		goto fail;

	/* the order the client loads them in */
	if (freerdp_channels_client_load_ex(channels, context->settings, static_entry, nullptr) != 0)
		goto fail;
	if (freerdp_channels_client_load_ex(channels, context->settings, drdynvc_entry, nullptr) != 0)
		goto fail;

	{
		rdpMcs* mcs = context->rdp->mcs;
		(void)strncpy(mcs->channels[0].Name, TEST_CHANNEL_NAME, CHANNEL_NAME_LEN);
		mcs->channels[0].ChannelId = TEST_CHANNEL_ID;
		mcs->channelCount = 1;
	}
	if (freerdp_channels_post_connect(channels, instance) != CHANNEL_RC_OK)
		goto fail;

	s_drdynvc.thread = CreateThread(nullptr, 0, drdynvc_thread, instance, 0, nullptr);
	if (!s_drdynvc.thread)
		goto fail;
	for (size_t x = 0; (x < 5000) && (get(&s_static.received) == 0); x++)
		Sleep(1);

	if (freerdp_channels_disconnect(channels, instance) != CHANNEL_RC_OK)
		goto fail;
	freerdp_channels_close(channels, instance);

	(void)printf("received %" PRId32 ", %" PRId32 " after the disconnect, disconnects: %" PRIuz
	             " static, %" PRIuz " drdynvc\n",
	             get(&s_static.received), get(&s_static.late), s_static.disconnects,
	             s_drdynvc.disconnects);
	if ((get(&s_static.received) > 0) && (get(&s_static.late) == 0) &&
	    (s_static.disconnects == 1) && (s_drdynvc.disconnects == 1))
		rc = 0;

fail:
	freerdp_client_context_free(context);
	return rc;
}
