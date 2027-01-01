/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Multitransport negotiation and measurement tests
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

/* What the main connection does around the UDP tunnel, which needs no tunnel: these run without
 * WITH_RDPEUDP too. */

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/synch.h>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/settings.h>

#include "../autodetect.h"
#include "../connection.h"
#include "../gcc.h"
#include "../multitransport.h"
#include "../rdp.h"

#define CHECK(cond)                                                                        \
	do                                                                                     \
	{                                                                                      \
		if (!(cond))                                                                       \
		{                                                                                  \
			(void)fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
			goto fail;                                                                     \
		}                                                                                  \
	} while (0)

static freerdp* new_client(void)
{
	freerdp* instance = freerdp_new();
	if (instance && !freerdp_context_new(instance))
	{
		freerdp_free(instance);
		return nullptr;
	}
	return instance;
}

static void free_client(freerdp* instance)
{
	if (!instance)
		return;
	freerdp_context_free(instance);
	freerdp_free(instance);
}

/* Clients offer UDP by default. Servers do not: nothing here listens for it, and a client that is
 * asked for a tunnel tries for seconds. */
static BOOL only_clients_offer_udp_by_default(void)
{
	BOOL rc = FALSE;
	rdpSettings* client = freerdp_settings_new(0);
	rdpSettings* server = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	CHECK(client && server);
	CHECK(freerdp_settings_get_uint32(client, FreeRDP_MultitransportFlags) ==
	      TRANSPORT_TYPE_UDP_FECR);
	CHECK(freerdp_settings_get_bool(client, FreeRDP_SupportMultitransportUdp));
	CHECK(freerdp_settings_get_uint32(server, FreeRDP_MultitransportFlags) == 0);
	rc = TRUE;
fail:
	freerdp_settings_free(client);
	freerdp_settings_free(server);
	return rc;
}

/* The flags a client is left with after the answer of a server, which has a multitransport block
 * with serverFlags or none. */
static BOOL negotiated_flags(BOOL block, UINT32 serverFlags, UINT32* flags)
{
	BOOL rc = FALSE;
	freerdp* instance = new_client();
	wStream* data = Stream_New(nullptr, 64);
	wStream* s = Stream_New(nullptr, 256);
	CHECK(instance && data && s);
	rdpContext* context = instance->context;
	CHECK(freerdp_settings_set_uint32(context->settings, FreeRDP_MultitransportFlags,
	                                  TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP));

	/* a message channel, so that the block is not the only thing that differs from nothing */
	Stream_Write_UINT16(data, 0x0C04); /* SC_MCS_MSGCHANNEL */
	Stream_Write_UINT16(data, 6);
	Stream_Write_UINT16(data, 1007);
	if (block)
	{
		Stream_Write_UINT16(data, 0x0C08); /* SC_MULTITRANSPORT */
		Stream_Write_UINT16(data, 8);
		Stream_Write_UINT32(data, serverFlags);
	}
	CHECK(gcc_write_conference_create_response(s, data));
	Stream_SealLength(s);
	Stream_ResetPosition(s);
	CHECK(gcc_read_conference_create_response(s, context->rdp->mcs));
	CHECK(context->rdp->mcs->messageChannelId == 1007);
	*flags = freerdp_settings_get_uint32(context->settings, FreeRDP_MultitransportFlags);
	rc = TRUE;
fail:
	Stream_Free(s, TRUE);
	Stream_Free(data, TRUE);
	free_client(instance);
	return rc;
}

static BOOL server_without_the_block_has_no_multitransport(void)
{
	BOOL rc = FALSE;
	UINT32 flags = 0;
	CHECK(negotiated_flags(TRUE, TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP, &flags));
	CHECK(flags == (TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP));
	CHECK(negotiated_flags(TRUE, TRANSPORT_TYPE_UDP_FECR | TRANSPORT_TYPE_UDP_FECL, &flags));
	CHECK(flags == TRANSPORT_TYPE_UDP_FECR);
	CHECK(negotiated_flags(FALSE, 0, &flags));
	CHECK(flags == 0);
	rc = TRUE;
fail:
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

static UINT32 s_bytes[2];
static UINT32 s_time[2];
static size_t s_results[2];

static BOOL on_bandwidth_result(WINPR_ATTR_UNUSED rdpAutoDetect* autodetect,
                                RDP_TRANSPORT_TYPE transport, WINPR_ATTR_UNUSED UINT16 responseType,
                                WINPR_ATTR_UNUSED UINT16 sequenceNumber, UINT32 timeDelta,
                                UINT32 byteCount)
{
	const size_t x = (transport == RDP_TRANSPORT_TCP) ? 0 : 1;
	s_results[x]++;
	s_bytes[x] = byteCount;
	s_time[x] = timeDelta;
	return FALSE; /* there is no connection to send the result on */
}

static void autodetect_request(rdpAutoDetect* autodetect, RDP_TRANSPORT_TYPE transport,
                               UINT16 requestType)
{
	BYTE buffer[6] = { 6, 0, 1, 0, (BYTE)(requestType & 0xFF), (BYTE)(requestType >> 8) };
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));
	/* fails for a Stop, see on_bandwidth_result */
	(void)autodetect_recv_request_packet(autodetect, transport, s);
}

/* The server measures the main connection and the tunnel at the same time. */
static BOOL transports_are_measured_separately(void)
{
	const UINT16 start = 0x0014;
	const UINT16 stop = 0x0429;
	BOOL rc = FALSE;
	freerdp* instance = new_client();
	CHECK(instance);
	rdpAutoDetect* autodetect = instance->context->rdp->autodetect;
	CHECK(freerdp_settings_set_bool(instance->context->settings, FreeRDP_NetworkAutoDetect, TRUE));
	autodetect->ClientBandwidthMeasureResult = on_bandwidth_result;

	autodetect_count_received(autodetect, RDP_TRANSPORT_TCP, 1); /* nothing runs yet */
	autodetect_request(autodetect, RDP_TRANSPORT_TCP, start);
	autodetect_count_received(autodetect, RDP_TRANSPORT_TCP, 1000);
	Sleep(60);
	autodetect_request(autodetect, RDP_TRANSPORT_UDP_R, start);
	autodetect_count_received(autodetect, RDP_TRANSPORT_UDP_R, 30);
	autodetect_count_received(autodetect, RDP_TRANSPORT_TCP, 2000);
	autodetect_request(autodetect, RDP_TRANSPORT_UDP_R, stop);
	CHECK(s_results[1] == 1);
	CHECK(s_bytes[1] == 30);
	autodetect_count_received(autodetect, RDP_TRANSPORT_UDP_R, 50); /* over there */
	autodetect_count_received(autodetect, RDP_TRANSPORT_TCP, 4000); /* still running here */
	autodetect_request(autodetect, RDP_TRANSPORT_TCP, stop);
	CHECK(s_results[0] == 1);
	CHECK(s_bytes[0] == 7000);
	CHECK(s_time[0] >= 50);
	CHECK(s_time[0] >= s_time[1]);
	rc = TRUE;
fail:
	free_client(instance);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

/* [MS-RDPBCGR] 3.2.5.6.1 */
static BOOL refused_reconnect_cookie_is_discarded(void)
{
	BOOL rc = FALSE;
	freerdp* instance = new_client();
	CHECK(instance);
	rdpSettings* settings = instance->context->settings;

	ARC_SC_PRIVATE_PACKET cookie = { .cbLen = 28, .version = 1, .logonId = 7 };
	memset(cookie.arcRandomBits, 0x5A, sizeof(cookie.arcRandomBits));
	CHECK(
	    freerdp_settings_set_pointer_len(settings, FreeRDP_ServerAutoReconnectCookie, &cookie, 1));

	BYTE pdu[] = { 0,    0, 0, 0,   0, 1, 16, 0, /* shareId, pad1, streamId, uncompressedLength */
		           0x32, 0, 0, 0,                /* PDUTYPE2_ARC_STATUS_PDU, not compressed */
		           0x22, 0, 0, 0xC0 };           /* arcStatus */
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	CHECK(rdp_recv_data_pdu(instance->context->rdp,
	                        Stream_StaticInit(&sbuffer, pdu, sizeof(pdu))) == STATE_RUN_SUCCESS);

	const ARC_SC_PRIVATE_PACKET empty = WINPR_C_ARRAY_INIT;
	const ARC_SC_PRIVATE_PACKET* left =
	    freerdp_settings_get_pointer(settings, FreeRDP_ServerAutoReconnectCookie);
	CHECK(left);
	CHECK(memcmp(left, &empty, sizeof(empty)) == 0);
	rc = TRUE;
fail:
	free_client(instance);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

static state_run_t server_receive_response(rdpRdp* rdp, UINT32 requestId)
{
	BYTE buffer[8] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));
	Stream_Write_UINT32(s, requestId);
	Stream_Write_UINT32(s, 0x80004004); /* E_ABORT */
	Stream_ResetPosition(s);
	return multitransport_recv_response(rdp->multitransport, s);
}

/* An Initiate Multitransport Response nobody waits for changes nothing, and does not end the
 * session either. */
static BOOL server_ignores_an_unexpected_response(void)
{
	BOOL rc = FALSE;
	freerdp_peer* peer = freerdp_peer_new(-1);
	CHECK(peer);
	CHECK(freerdp_peer_context_new(peer));
	rdpRdp* rdp = peer->context->rdp;

	CHECK(rdp_server_transition_to_state(rdp, CONNECTION_STATE_ACTIVE));
	CHECK(server_receive_response(rdp, 1) == STATE_RUN_SUCCESS);
	CHECK(rdp_get_state(rdp) == CONNECTION_STATE_ACTIVE);
	rc = TRUE;
fail:
	if (peer)
		freerdp_peer_context_free(peer);
	freerdp_peer_free(peer);
	return rc;
}

/* The one it waits for continues the connection sequence. */
static BOOL server_continues_after_the_response(void)
{
	BOOL rc = FALSE;
	freerdp_peer* peer = freerdp_peer_new(-1);
	CHECK(peer);
	CHECK(freerdp_peer_context_new(peer));
	rdpRdp* rdp = peer->context->rdp;

	CHECK(rdp_server_transition_to_state(rdp,
	                                     CONNECTION_STATE_MULTITRANSPORT_BOOTSTRAPPING_RESPONSE));
	CHECK(server_receive_response(rdp, 0) == STATE_RUN_CONTINUE);
	CHECK(rdp_get_state(rdp) == CONNECTION_STATE_CAPABILITIES_EXCHANGE_DEMAND_ACTIVE);
	rc = TRUE;
fail:
	if (peer)
		freerdp_peer_context_free(peer);
	freerdp_peer_free(peer);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

typedef struct
{
	const char* name;
	BOOL (*fn)(void);
} TestCase;

static const TestCase cases[] = {
	{ "only_clients_offer_udp_by_default", only_clients_offer_udp_by_default },
	{ "server_without_the_block_has_no_multitransport",
	  server_without_the_block_has_no_multitransport },
	{ "transports_are_measured_separately", transports_are_measured_separately },
	{ "refused_reconnect_cookie_is_discarded", refused_reconnect_cookie_is_discarded },
	{ "server_ignores_an_unexpected_response", server_ignores_an_unexpected_response },
	{ "server_continues_after_the_response", server_continues_after_the_response },
};

int TestMultitransport(int argc, char* argv[])
{
	const char* only = (argc > 1) ? argv[1] : nullptr; /* the name of one case */
	int rc = 0;
	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		if (only && (strcmp(only, cases[x].name) != 0))
			continue;
		const BOOL ok = cases[x].fn();
		(void)printf("%s %s\n", ok ? "ok    " : "FAILED", cases[x].name);
		if (!ok)
			rc = -1;
	}
	return rc;
}
