/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP-UDP transport unit test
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

/* The client side of RDP-UDP against a server played by the test over a loopback socket.
 *
 * Nothing in rdpudp.c is opened up for this: the test answers the SYN, sends the datagrams a
 * Windows server would, and reads what the client delivers through its receive callback and
 * sends back on the wire. */

#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>
#include <winpr/wlog.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "../rdpudp.h"

#define TAG "com.freerdp.core.test.rdpudp"

/* [MS-RDPEUDP] 2.2.2.1 uFlags */
#define FLAG_SYN 0x0001
#define FLAG_ACK 0x0004
#define FLAG_DATA 0x0008
#define FLAG_CN 0x0020
#define FLAG_CWR 0x0040
#define FLAG_ACK_OF_ACKS 0x0100
#define FLAG_SYNEX 0x1000

/* [MS-RDPEUDP2] 2.2.1.1 Flags */
#define V3_ACK 0x001
#define V3_DATA 0x004
#define V3_ACKVEC 0x008
#define V3_AOA 0x010
#define V3_OVERHEADSIZE 0x040
#define V3_DELAYACKINFO 0x100

#define V3_TYPE_STANDARD 0
#define V3_TYPE_DUMMY 8

#define SYN_LENGTH 1232
#define SMALL_SYN_LENGTH 1132
#define PEER_INITIAL_SEQUENCE 0x1000
#define INITIAL_WINDOW 10
#define FIRST_SEQUENCE 100

#define CHECK(cond)                                                                        \
	do                                                                                     \
	{                                                                                      \
		if (!(cond))                                                                       \
		{                                                                                  \
			(void)fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
			goto fail;                                                                     \
		}                                                                                  \
	} while (0)

/* A datagram the client sent, decoded. */
typedef struct
{
	UINT16 flags;
	BYTE logWindow;
	UINT16 ack;
	BOOL hasAoA;
	UINT16 aoa;
	BOOL hasData;
	UINT16 dataSeq;
	UINT16 channelSeq;
	BYTE payload[64];
	size_t payloadLength;
	UINT16 vecBase;
	BYTE vec[127];
	size_t vecLength;
} V3Packet;

/* A datagram the client sent in version 2, decoded. */
typedef struct
{
	UINT32 sourceAck;
	UINT16 window;
	UINT16 flags;
	BYTE vec[64];
	size_t vecLength;
	UINT32 coded;
	UINT32 source;
	size_t payloadLength;
} V2Packet;

#define MAX_SEEN 256

typedef struct
{
	SOCKET server;
	struct sockaddr_in serverAddr;
	rdpUdp* udp;
	wStream* delivered;

	/* what the client sent since the last drain, the newest MAX_SEEN of it */
	V3Packet seen[MAX_SEEN];
	size_t seenCount;

	/* version 2 */
	V2Packet seen2[MAX_SEEN];
	size_t seen2Count;
	UINT32 initialSequence; /* of the client */
} TestCtx;

/* ---------------------------------------------------------------------------------------- */
/* The server's socket                                                                       */
/* ---------------------------------------------------------------------------------------- */

static BOOL on_receive(void* custom, const BYTE* data, size_t length)
{
	TestCtx* ctx = custom;
	if (!Stream_EnsureRemainingCapacity(ctx->delivered, length))
		return FALSE;
	Stream_Write(ctx->delivered, data, length);
	return TRUE;
}

static BOOL server_open(TestCtx* ctx)
{
	ctx->server = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (ctx->server == INVALID_SOCKET)
		return FALSE;

	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (_bind(ctx->server, (const struct sockaddr*)&addr, sizeof(addr)) != 0)
		return FALSE;

	socklen_t length = sizeof(ctx->serverAddr);
	if (_getsockname(ctx->server, (struct sockaddr*)&ctx->serverAddr, &length) != 0)
		return FALSE;

	u_long arg = 1;
	return _ioctlsocket(ctx->server, FIONBIO, &arg) == 0;
}

/* One datagram from the client, waiting up to timeoutMs for it. 0 when none came. The client keeps
 * running meanwhile: how long it holds an acknowledgement back depends on the round trip, which
 * on a loopback socket is however long the test took to answer the SYN. */
static size_t server_recv(TestCtx* ctx, BYTE* buffer, size_t size, UINT32 timeoutMs)
{
	const UINT64 deadline = GetTickCount64() + timeoutMs;
	while (TRUE)
	{
		const int rc = _recv(ctx->server, (char*)buffer, (int)size, 0);
		if (rc > 0)
			return (size_t)rc;
		if (GetTickCount64() >= deadline)
			return 0;
		Sleep(1);
		if (rdpudp_get_state(ctx->udp) == RDPUDP_STATE_ESTABLISHED)
			(void)rdpudp_check(ctx->udp);
	}
}

static BOOL server_send_raw(TestCtx* ctx, const BYTE* data, size_t length)
{
	return _send(ctx->server, (const char*)data, (int)length, 0) == (int)length;
}

/* Lets the client read what arrived and run its timers. */
static BOOL pump(TestCtx* ctx)
{
	Sleep(1);
	return rdpudp_check(ctx->udp);
}

/* ---------------------------------------------------------------------------------------- */
/* RDP-UDP2 packets ([MS-RDPEUDP2] 2.2.1)                                                    */
/* ---------------------------------------------------------------------------------------- */

static void write_uint24(wStream* s, UINT32 value)
{
	Stream_Write_UINT8(s, (BYTE)(value & 0xFF));
	Stream_Write_UINT8(s, (BYTE)((value >> 8) & 0xFF));
	Stream_Write_UINT8(s, (BYTE)((value >> 16) & 0xFF));
}

/* What the test server puts in one packet. */
typedef struct
{
	BOOL dummy;
	BOOL hasAck;
	UINT16 ack;
	BOOL hasDelayAck;
	BYTE maxDelayedAcks;
	UINT16 delayedAckTimeout;
	BOOL hasAoA;
	UINT16 aoa;
	BOOL hasData;
	UINT16 dataSeq;
	UINT16 channelSeq;
	const BYTE* payload;
	size_t payloadLength;
	BOOL hasVector;
	UINT16 vecBase;
	const BYTE* vec;
	size_t vecLength;
} V3Out;

/* Encodes the packet the way Windows puts it on the wire: prefix byte in front, a short layout
 * padded to 7 bytes, then the first and eighth byte swapped. */
static BOOL server_send_v3(TestCtx* ctx, const V3Out* out)
{
	BYTE wire[1500] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));

	UINT16 flags = 0;
	if (out->hasAck)
		flags |= V3_ACK;
	if (out->hasDelayAck)
		flags |= V3_DELAYACKINFO;
	if (out->hasAoA)
		flags |= V3_AOA;
	if (out->hasData)
		flags |= V3_DATA;
	if (out->hasVector)
		flags |= V3_ACKVEC;

	Stream_Seek(s, 1); /* the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(flags | (15u << 12)));
	if (out->hasAck)
	{
		Stream_Write_UINT16(s, out->ack); /* SeqNum */
		write_uint24(s, 0);               /* receivedTS */
		Stream_Write_UINT8(s, 0);         /* sendAckTimeGapInMs */
		Stream_Write_UINT8(s, 0);         /* numDelayedAcks */
	}
	if (out->hasDelayAck)
	{
		Stream_Write_UINT8(s, out->maxDelayedAcks);     /* MaxDelayedAcks */
		Stream_Write_UINT16(s, out->delayedAckTimeout); /* DelayedAckTimeoutInMs */
	}
	if (out->hasAoA)
		Stream_Write_UINT16(s, out->aoa);
	if (out->hasData)
		Stream_Write_UINT16(s, out->dataSeq);
	if (out->hasVector)
	{
		Stream_Write_UINT16(s, out->vecBase);        /* BaseSeqNum */
		Stream_Write_UINT8(s, (BYTE)out->vecLength); /* no TimeStamp, codedAckVecSize */
		Stream_Write(s, out->vec, out->vecLength);
	}
	if (out->hasData)
	{
		Stream_Write_UINT16(s, out->channelSeq);
		Stream_Write(s, out->payload, out->payloadLength);
	}

	const size_t layout = Stream_GetPosition(s) - 1;
	BYTE shortLength = 7;
	if (layout < 7)
	{
		shortLength = (BYTE)layout;
		Stream_Zero(s, 7 - layout);
	}
	const size_t length = Stream_GetPosition(s);
	const BYTE type = out->dummy ? V3_TYPE_DUMMY : V3_TYPE_STANDARD;
	wire[0] = (BYTE)((shortLength << 5) | (type << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return server_send_raw(ctx, wire, length);
}

static BOOL send_data(TestCtx* ctx, UINT16 dataSeq, UINT16 channelSeq, const char* text)
{
	const V3Out out = { .hasData = TRUE,
		                .dataSeq = dataSeq,
		                .channelSeq = channelSeq,
		                .payload = (const BYTE*)text,
		                .payloadLength = strlen(text) };
	return server_send_v3(ctx, &out);
}

static BOOL send_aoa(TestCtx* ctx, UINT16 aoa)
{
	const V3Out out = { .hasAoA = TRUE, .aoa = aoa };
	return server_send_v3(ctx, &out);
}

static BOOL send_ack(TestCtx* ctx, UINT16 ack)
{
	const V3Out out = { .hasAck = TRUE, .ack = ack };
	return server_send_v3(ctx, &out);
}

/* An ACK vector of one state map: bit 0 is the packet base, a set bit one that arrived. */
static BOOL send_ack_map(TestCtx* ctx, UINT16 base, BYTE map)
{
	const V3Out out = { .hasVector = TRUE, .vecBase = base, .vec = &map, .vecLength = 1 };
	return server_send_v3(ctx, &out);
}

static BOOL parse_v3(const BYTE* wire, size_t length, V3Packet* packet)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	if ((length < 8) || (length > sizeof(buffer)))
		return FALSE;
	memcpy(buffer, wire, length);
	const BYTE eighth = buffer[7];
	buffer[7] = buffer[0];
	buffer[0] = eighth;

	memset(packet, 0, sizeof(*packet));
	const BYTE prefix = buffer[0];
	const BYTE shortLength = prefix >> 5;
	if (shortLength < 7)
		length = 1ull + shortLength;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, buffer + 1, length - 1);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
		return FALSE;
	const UINT16 header = Stream_Get_UINT16(s);
	packet->flags = header & 0x0FFF;
	packet->logWindow = (BYTE)(header >> 12);

	if (packet->flags & V3_ACK)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 7))
			return FALSE;
		packet->ack = Stream_Get_UINT16(s);
		Stream_Seek(s, 4); /* receivedTS, sendAckTimeGapInMs */
		const size_t delayed = Stream_Get_UINT8(s) & 0x0F;
		if (!Stream_SafeSeek(s, delayed))
			return FALSE;
	}
	if ((packet->flags & V3_OVERHEADSIZE) && !Stream_SafeSeek(s, 1))
		return FALSE;
	if ((packet->flags & V3_DELAYACKINFO) && !Stream_SafeSeek(s, 3))
		return FALSE;
	if (packet->flags & V3_AOA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->hasAoA = TRUE;
		packet->aoa = Stream_Get_UINT16(s);
	}
	if (packet->flags & V3_DATA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->dataSeq = Stream_Get_UINT16(s);
	}
	if (packet->flags & V3_ACKVEC)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 3))
			return FALSE;
		packet->vecBase = Stream_Get_UINT16(s);
		const BYTE control = Stream_Get_UINT8(s);
		if ((control & 0x80) && !Stream_SafeSeek(s, 4)) /* TimeStamp, SendAckTimeGapInMs */
			return FALSE;
		packet->vecLength = control & 0x7F;
		if (!Stream_CheckAndLogRequiredLength(TAG, s, packet->vecLength))
			return FALSE;
		Stream_Read(s, packet->vec, packet->vecLength);
	}
	if (packet->flags & V3_DATA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->hasData = TRUE;
		packet->channelSeq = Stream_Get_UINT16(s);
		packet->payloadLength = Stream_GetRemainingLength(s);
		if (packet->payloadLength > sizeof(packet->payload))
			packet->payloadLength = sizeof(packet->payload);
		Stream_Read(s, packet->payload, packet->payloadLength);
	}
	return TRUE;
}

/* Reads everything the client sent, until nothing more arrives for waitMs. */
static BOOL drain(TestCtx* ctx, UINT32 waitMs)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	ctx->seenCount = 0;
	size_t length = 0;
	while ((length = server_recv(ctx, buffer, sizeof(buffer), waitMs)) > 0)
	{
		V3Packet packet = WINPR_C_ARRAY_INIT;
		if (!parse_v3(buffer, length, &packet))
			return FALSE;
		if (ctx->seenCount == MAX_SEEN)
		{
			memmove(&ctx->seen[0], &ctx->seen[1], sizeof(ctx->seen[0]) * (MAX_SEEN - 1));
			ctx->seenCount--;
		}
		ctx->seen[ctx->seenCount++] = packet;
	}
	return TRUE;
}

/* Reads what the client sent until want DATA packets are in, or timeoutMs passed. */
static BOOL collect_data(TestCtx* ctx, size_t want, UINT32 timeoutMs)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	ctx->seenCount = 0;
	size_t count = 0;
	while (count < want)
	{
		const size_t length = server_recv(ctx, buffer, sizeof(buffer), timeoutMs);
		if (length == 0)
			return FALSE;
		if (ctx->seenCount == MAX_SEEN)
			return FALSE;
		V3Packet* packet = &ctx->seen[ctx->seenCount++];
		if (!parse_v3(buffer, length, packet))
			return FALSE;
		if (packet->hasData)
			count++;
	}
	return TRUE;
}

/* The newest acknowledgement the client sent, ACK or ACK vector. */
static const V3Packet* last_ack(const TestCtx* ctx)
{
	for (size_t x = ctx->seenCount; x > 0; x--)
	{
		const V3Packet* packet = &ctx->seen[x - 1];
		if (packet->flags & (V3_ACK | V3_ACKVEC))
			return packet;
	}
	return nullptr;
}

static size_t count_data(const TestCtx* ctx)
{
	size_t count = 0;
	for (size_t x = 0; x < ctx->seenCount; x++)
	{
		if (ctx->seen[x].hasData)
			count++;
	}
	return count;
}

static const V3Packet* first_data(const TestCtx* ctx)
{
	for (size_t x = 0; x < ctx->seenCount; x++)
	{
		if (ctx->seen[x].hasData)
			return &ctx->seen[x];
	}
	return nullptr;
}

static BOOL delivered_is(const TestCtx* ctx, const char* expected)
{
	const size_t length = strlen(expected);
	return (Stream_GetPosition(ctx->delivered) == length) &&
	       (memcmp(Stream_Buffer(ctx->delivered), expected, length) == 0);
}

/* What was delivered after the first offset bytes. */
static BOOL delivered_tail_is(const TestCtx* ctx, size_t offset, const char* expected)
{
	const size_t length = strlen(expected);
	return (Stream_GetPosition(ctx->delivered) == offset + length) &&
	       (memcmp(Stream_Buffer(ctx->delivered) + offset, expected, length) == 0);
}

/* ---------------------------------------------------------------------------------------- */
/* Connection setup                                                                          */
/* ---------------------------------------------------------------------------------------- */

static const BYTE cookieHash[32] = { 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA };

typedef struct
{
	size_t length;
	UINT16 flags;
	UINT32 initialSequence;
	UINT16 version;
	BYTE cookie[32];
} SynInfo;

static void ctx_free(TestCtx* ctx)
{
	rdpudp_free(ctx->udp);
	if (ctx->server != INVALID_SOCKET)
		closesocket(ctx->server);
	Stream_Free(ctx->delivered, TRUE);
	memset(ctx, 0, sizeof(*ctx));
	ctx->server = INVALID_SOCKET;
}

/* Starts the client and reads its SYN, the connection is left in SYN_SENT. */
static BOOL ctx_start(TestCtx* ctx, BOOL offerV3, SynInfo* syn)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->server = INVALID_SOCKET;
	ctx->delivered = Stream_New(nullptr, 1024);
	if (!ctx->delivered || !server_open(ctx))
		return FALSE;

	ctx->udp = rdpudp_new(WLog_Get(TAG), offerV3 ? cookieHash : nullptr, on_receive, ctx);
	if (!ctx->udp)
		return FALSE;
	if (!rdpudp_connect(ctx->udp, (const struct sockaddr*)&ctx->serverAddr,
	                    sizeof(ctx->serverAddr)))
		return FALSE;

	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	struct sockaddr_in from = WINPR_C_ARRAY_INIT;
	int fromLength = sizeof(from);
	const UINT64 deadline = GetTickCount64() + 1000;
	int rc = -1;
	while ((rc = _recvfrom(ctx->server, (char*)buffer, sizeof(buffer), 0, (struct sockaddr*)&from,
	                       &fromLength)) <= 0)
	{
		if (GetTickCount64() >= deadline)
			return FALSE;
		Sleep(1);
	}
	if (_connect(ctx->server, (const struct sockaddr*)&from, fromLength) != 0)
		return FALSE;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, buffer, (size_t)rc);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 20))
		return FALSE;
	syn->length = (size_t)rc;
	Stream_Seek(s, 6); /* snSourceAck, uReceiveWindowSize */
	syn->flags = Stream_Get_UINT16_BE(s);
	syn->initialSequence = Stream_Get_UINT32_BE(s);
	Stream_Seek(s, 6); /* MTUs, uSynExFlags */
	syn->version = Stream_Get_UINT16_BE(s);
	if (Stream_GetRemainingLength(s) >= sizeof(syn->cookie))
		Stream_Read(s, syn->cookie, sizeof(syn->cookie));
	return TRUE;
}

static BOOL send_syn_ack_ex(TestCtx* ctx, UINT32 acknowledged, UINT16 version, UINT16 window,
                            UINT16 upMtu, UINT16 downMtu)
{
	BYTE wire[20] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Write_UINT32_BE(s, acknowledged); /* snSourceAck */
	Stream_Write_UINT16_BE(s, window);       /* uReceiveWindowSize */
	Stream_Write_UINT16_BE(s, FLAG_SYN | FLAG_ACK | FLAG_SYNEX);
	Stream_Write_UINT32_BE(s, PEER_INITIAL_SEQUENCE); /* snInitialSequenceNumber */
	Stream_Write_UINT16_BE(s, upMtu);
	Stream_Write_UINT16_BE(s, downMtu);
	Stream_Write_UINT16_BE(s, 0x0001); /* RDPUDP_VERSION_INFO_VALID */
	Stream_Write_UINT16_BE(s, version);
	return server_send_raw(ctx, wire, sizeof(wire));
}

static BOOL send_syn_ack(TestCtx* ctx, UINT32 acknowledged, UINT16 version)
{
	return send_syn_ack_ex(ctx, acknowledged, version, 64, SYN_LENGTH, SYN_LENGTH);
}

static BOOL wait_established(TestCtx* ctx, UINT16 version)
{
	for (size_t x = 0; x < 100; x++)
	{
		if (!pump(ctx))
			return FALSE;
		if (rdpudp_get_state(ctx->udp) == RDPUDP_STATE_ESTABLISHED)
			return rdpudp_get_version(ctx->udp) == version;
	}
	return FALSE;
}

/* A client connected with RDP-UDP version 3, the way a Windows server answers, over a path where
 * the exchange took rttMs. */
static BOOL ctx_connect_rtt(TestCtx* ctx, UINT32 rttMs)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(ctx, TRUE, &syn))
		return FALSE;
	Sleep(rttMs);
	if (!send_syn_ack(ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_3))
		return FALSE;
	return wait_established(ctx, RDPUDP_PROTOCOL_VERSION_3);
}

static BOOL ctx_connect(TestCtx* ctx)
{
	return ctx_connect_rtt(ctx, 0);
}

/* A client connected with version 2, to a server that takes window datagrams at once. */
static BOOL ctx_connect_v2(TestCtx* ctx, UINT16 window)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(ctx, FALSE, &syn))
		return FALSE;
	ctx->initialSequence = syn.initialSequence;
	if (!send_syn_ack_ex(ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_2, window, SYN_LENGTH,
	                     SYN_LENGTH))
		return FALSE;
	return wait_established(ctx, RDPUDP_PROTOCOL_VERSION_2);
}

/* ---------------------------------------------------------------------------------------- */
/* RDP-UDP version 2 datagrams ([MS-RDPEUDP] 2.2.2)                                          */
/* ---------------------------------------------------------------------------------------- */

/* What the test server puts in one datagram. An element of the ACK vector is the state (0 received,
 * 3 missing) in the upper two bits and the length of the run less one in the others. */
typedef struct
{
	UINT32 sourceAck;
	UINT16 window;
	UINT16 flags; /* besides ACK and DATA */
	const BYTE* vec;
	size_t vecLength;
	BOOL hasData;
	UINT32 source;
} V2Out;

static BOOL server_send_v2(TestCtx* ctx, const V2Out* out)
{
	BYTE wire[128] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	UINT16 flags = out->flags | FLAG_ACK;
	if (out->hasData)
		flags |= FLAG_DATA;
	Stream_Write_UINT32_BE(s, out->sourceAck);
	Stream_Write_UINT16_BE(s, out->window);
	Stream_Write_UINT16_BE(s, flags);
	Stream_Write_UINT16_BE(s, (UINT16)out->vecLength);
	Stream_Write(s, out->vec, out->vecLength);
	Stream_Zero(s, (4 - ((2 + out->vecLength) % 4)) % 4);
	if (out->hasData)
	{
		Stream_Write_UINT32_BE(s, out->source); /* snCoded */
		Stream_Write_UINT32_BE(s, out->source); /* snSourceStart */
		Stream_Write_UINT8(s, 'd');
	}
	return server_send_raw(ctx, wire, Stream_GetPosition(s));
}

static BOOL parse_v2(const BYTE* wire, size_t length, V2Packet* packet)
{
	memset(packet, 0, sizeof(*packet));
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, wire, length);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
		return FALSE;
	packet->sourceAck = Stream_Get_UINT32_BE(s);
	packet->window = Stream_Get_UINT16_BE(s);
	packet->flags = Stream_Get_UINT16_BE(s);
	if (packet->flags & FLAG_ACK)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->vecLength = Stream_Get_UINT16_BE(s);
		const size_t padding = (4 - ((2 + packet->vecLength) % 4)) % 4;
		if ((packet->vecLength > sizeof(packet->vec)) ||
		    !Stream_CheckAndLogRequiredLength(TAG, s, packet->vecLength + padding))
			return FALSE;
		Stream_Read(s, packet->vec, packet->vecLength);
		Stream_Seek(s, padding);
	}
	if ((packet->flags & FLAG_ACK_OF_ACKS) && !Stream_SafeSeek(s, 4))
		return FALSE;
	if (packet->flags & FLAG_DATA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
			return FALSE;
		packet->coded = Stream_Get_UINT32_BE(s);
		packet->source = Stream_Get_UINT32_BE(s);
		packet->payloadLength = Stream_GetRemainingLength(s);
	}
	return TRUE;
}

/* Reads everything the client sent, until nothing more arrives for waitMs. */
static BOOL drain_v2(TestCtx* ctx, UINT32 waitMs)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	ctx->seen2Count = 0;
	size_t length = 0;
	while ((length = server_recv(ctx, buffer, sizeof(buffer), waitMs)) > 0)
	{
		if ((ctx->seen2Count == MAX_SEEN) ||
		    !parse_v2(buffer, length, &ctx->seen2[ctx->seen2Count]))
			return FALSE;
		ctx->seen2Count++;
	}
	return TRUE;
}

/* The n-th datagram with data, from 0. */
static const V2Packet* data_v2(const TestCtx* ctx, size_t n)
{
	for (size_t x = 0; x < ctx->seen2Count; x++)
	{
		if ((ctx->seen2[x].flags & FLAG_DATA) && (n-- == 0))
			return &ctx->seen2[x];
	}
	return nullptr;
}

static size_t count_data_v2(const TestCtx* ctx)
{
	size_t count = 0;
	while (data_v2(ctx, count))
		count++;
	return count;
}

/* Delivers count chunks of one byte from the server, the stream moving on from channel
 * sequence *channel and data sequence *dataSeq. A batch stays well inside the socket buffer of
 * the client, which loses datagrams beyond it like any other. */
static BOOL stream_ahead(TestCtx* ctx, UINT16* dataSeq, UINT16* channel, size_t count)
{
	while (count > 0)
	{
		const size_t batch = (count > 64) ? 64 : count;
		for (size_t x = 0; x < batch; x++)
		{
			if (!send_data(ctx, *dataSeq, *channel, "."))
				return FALSE;
			(*dataSeq)++;
			(*channel)++;
		}
		if (!pump(ctx) || !drain(ctx, 0))
			return FALSE;
		count -= batch;
	}
	return TRUE;
}

/* ---------------------------------------------------------------------------------------- */
/* The SYN exchange                                                                          */
/* ---------------------------------------------------------------------------------------- */

static BOOL syn_offers_version_3_with_the_cookie_hash(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, TRUE, &syn));
	/* [MS-RDPEUDP] 3.1.5.1.1: zero padded to the MTU, which validates the path MTU */
	CHECK(syn.length == SYN_LENGTH);
	CHECK((syn.flags & (FLAG_SYN | FLAG_SYNEX)) == (FLAG_SYN | FLAG_SYNEX));
	CHECK(syn.version == RDPUDP_PROTOCOL_VERSION_3);
	CHECK(memcmp(syn.cookie, cookieHash, sizeof(cookieHash)) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL syn_offers_version_2_without_a_cookie_hash(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, FALSE, &syn));
	CHECK(syn.length == SYN_LENGTH);
	CHECK(syn.version == RDPUDP_PROTOCOL_VERSION_2);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Receiving                                                                                 */
/* ---------------------------------------------------------------------------------------- */

static BOOL dummy_packets_are_acknowledged_but_not_delivered(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));

	const V3Out dummy = { .dummy = TRUE,
		                  .hasData = TRUE,
		                  .dataSeq = FIRST_SEQUENCE,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"junk",
		                  .payloadLength = 4 };
	CHECK(server_send_v3(&ctx, &dummy));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, ""));

	/* the dummy took no channel sequence, this is the first chunk of the stream */
	CHECK(send_data(&ctx, FIRST_SEQUENCE + 1, 1, "payload"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "payload"));

	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK));
	CHECK(ack->ack == FIRST_SEQUENCE + 1);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A lost chunk comes back under a new data sequence number with its original channel sequence,
 * so it arrives after the chunks that follow it. Handing the stream up in arrival order
 * corrupts the TLS record layer above. */
static BOOL retransmission_is_reordered_back_into_the_stream(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 101, 3, "c"));
	CHECK(send_data(&ctx, 102, 4, "d"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "a"));

	CHECK(send_data(&ctx, 103, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abcd"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An AckOfAcks writes off a data sequence number the peer stopped resending (a dummy). It moves
 * the window, the stream is ordered by channel sequence and stays as it is. */
static BOOL ack_of_acks_advances_the_window_without_touching_the_stream(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	/* 101 is a dummy that never arrives */
	CHECK(send_data(&ctx, 102, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "ab"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACKVEC) && (ack->vecBase == 101));

	CHECK(send_aoa(&ctx, 102));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK));
	CHECK(ack->ack == 102);
	CHECK(delivered_is(&ctx, "ab"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL send_data_aoa(TestCtx* ctx, UINT16 dataSeq, UINT16 channelSeq, const char* text,
                          UINT16 aoa)
{
	const V3Out out = { .hasAoA = TRUE,
		                .aoa = aoa,
		                .hasData = TRUE,
		                .dataSeq = dataSeq,
		                .channelSeq = channelSeq,
		                .payload = (const BYTE*)text,
		                .payloadLength = strlen(text) };
	return server_send_v3(ctx, &out);
}

/* Windows at times sends a data packet with the next sequence number as its AckOfAcks, past the
 * packet itself. Its chunk is still data: dropped but acknowledged, it is never resent and the
 * stream stops for good behind it. */
static BOOL ack_of_acks_past_its_own_packet_keeps_the_chunk(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data_aoa(&ctx, 101, 2, "b", 102));
	CHECK(send_data_aoa(&ctx, 102, 3, "c", 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 102));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* With its AckOfAcks past the packet itself, the peer has the acknowledgment for that packet
 * already. Windows ends the connection on an ACK vector reporting it: 00e4 with AckOfAcks 00e5 in
 * a capture, its ACK vector followed 0.8 s later. */
static BOOL ack_of_acks_past_its_own_packet_gets_no_ack_vector(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	CHECK(send_data_aoa(&ctx, 101, 2, "b", 102));
	CHECK(send_data_aoa(&ctx, 102, 3, "c", 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	for (size_t x = 0; x < ctx.seenCount; x++)
		CHECK(!(ctx.seen[x].flags & V3_ACKVEC));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 102));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The same further ahead: the chunk is kept and the sequence numbers the AckOfAcks gives up are
 * not reported missing afterwards. */
static BOOL ack_of_acks_far_past_its_own_packet_keeps_the_chunk(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data_aoa(&ctx, 101, 2, "b", 104));
	CHECK(send_data(&ctx, 104, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 104));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A packet the peer gave up on with an AckOfAcks can still arrive late. Its chunk fills the hole
 * at once ([MS-RDPEUDP2] 3.1.1.2.4.2), and the resend that follows is not handed up twice. */
static BOOL late_packet_behind_the_window_fills_the_hole(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	/* 101, carrying channel sequence 2, is delayed */
	CHECK(send_data(&ctx, 102, 3, "c"));
	CHECK(send_aoa(&ctx, 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "a"));

	CHECK(send_data(&ctx, 101, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));

	/* the peer's resend of channel sequence 2 */
	CHECK(send_data(&ctx, 103, 2, "b"));
	CHECK(send_data(&ctx, 104, 4, "d"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abcd"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The peer resends a packet when our acknowledgement got lost. Staying silent would make it
 * resend until it gives up. */
static BOOL retransmitted_packets_are_acknowledged_again(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx));

	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "first"));
	CHECK(drain(&ctx, 20));
	/* behind the window now, it is acknowledged on its own: one run of one received packet */
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACKVEC) && (ack->vecBase == 100) && (ack->vecLength == 1) &&
	      (ack->vec[0] == (0x80 | 0x40 | 1)));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A data packet of ours carries a cumulative ACK when one is pending. While a packet behind the
 * window waits for its ACK vector, that ACK would take the vector's place, and nothing would send
 * the vector until the next standalone ACK. */
static BOOL ack_vector_is_not_lost_to_outgoing_data(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the peer lets our acknowledgements wait 200 ms */
	const V3Out first = { .hasDelayAck = TRUE,
		                  .maxDelayedAcks = 8,
		                  .delayedAckTimeout = 200,
		                  .hasData = TRUE,
		                  .dataSeq = 100,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"first",
		                  .payloadLength = 5 };
	CHECK(server_send_v3(&ctx, &first));
	CHECK(pump(&ctx));
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx));

	/* the peer resends it, behind the window now, and our data goes out before its ACK is due */
	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && !(sent->flags & V3_ACK));

	/* once due, the resent packet is acknowledged on its own */
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	BOOL vector = FALSE;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		if ((p->flags & V3_ACKVEC) && (p->vecBase == 100) && (p->vecLength == 1) &&
		    (p->vec[0] == (0x80 | 0x40 | 1)))
			vector = TRUE;
	}
	CHECK(vector);
	CHECK(delivered_is(&ctx, "first"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A resend under a new data sequence number repeats a channel sequence already handed up.
 * Delivering it again duplicates bytes in the stream. */
static BOOL retransmitted_channel_data_is_not_delivered_twice(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 101, 2, "b"));
	CHECK(send_data(&ctx, 102, 2, "b"));
	CHECK(send_data(&ctx, 103, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL gap_produces_an_ack_vector_rather_than_a_cumulative_ack(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 102, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack);
	CHECK((ack->flags & V3_ACKVEC) && !(ack->flags & V3_ACK));
	CHECK(ack->vecBase == 101);
	/* bit 0 is the base (101, missing), bit 1 is 102 (received) */
	CHECK((ack->vecLength == 1) && (ack->vec[0] == 0x02));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL ack_advertises_the_largest_window(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 100));
	/* Windows always advertises 2^15 * MTU, a smaller window throttles its sender */
	CHECK(ack->logWindow == 15);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Windows wraps the channel sequence 65535 -> 1, skipping 0. Waiting for a 0 the peer never sends
 * stalls the stream for good while the transport stays healthy. */
static BOOL channel_sequence_wraps_past_zero(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	UINT16 dataSeq = FIRST_SEQUENCE;
	UINT16 channel = 1;
	CHECK(stream_ahead(&ctx, &dataSeq, &channel, 65534));
	CHECK(channel == 65535);
	const size_t before = Stream_GetPosition(ctx.delivered);
	CHECK(before == 65534);

	CHECK(send_data(&ctx, dataSeq, 65535, "f"));
	CHECK(send_data(&ctx, (UINT16)(dataSeq + 1), 1, "a"));
	CHECK(pump(&ctx));
	CHECK(delivered_tail_is(&ctx, before, "fa"));

	CHECK(send_data(&ctx, (UINT16)(dataSeq + 2), 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_tail_is(&ctx, before, "fab"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A packet captured from Windows: an ACK with one delayed acknowledgement ahead of the data.
 * Reading numDelayedAcks from the wrong nibble shifts DataHeader and loses the payload. */
static BOOL real_server_ack_with_delayed_acks_and_data(void)
{
	static const BYTE raw[] = { 0x00, 0x45, 0xf0, 0x66, 0x00, 0x03, 0x22, 0xe0,
		                        0x00, 0x01, 0x54, 0x08, 0xe0, 0x00, 0x02, 0x00,
		                        0x17, 0x03, 0x03, 0x00, 0x62, 0x56, 0x2c, 0x9f };
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the captured packet is data sequence 224 carrying channel sequence 2 */
	CHECK(send_data(&ctx, 223, 1, "a"));
	CHECK(server_send_raw(&ctx, raw, sizeof(raw)));
	CHECK(pump(&ctx));
	CHECK(Stream_GetPosition(ctx.delivered) > 6);
	CHECK(memcmp(Stream_Buffer(ctx.delivered), "a\x17\x03\x03\x00\x62", 6) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Sending                                                                                   */
/* ---------------------------------------------------------------------------------------- */

/* AckOfAcks is the lowest of our data sequence numbers still awaiting acknowledgement. It goes
 * out when it changes, sending the sequence being transmitted would make the peer abandon every
 * packet still in flight. */
static BOOL ack_of_acks_reports_the_oldest_unacknowledged_packet(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"1", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && sent->hasAoA && (sent->aoa == FIRST_SEQUENCE));

	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"2", 1));
	CHECK(drain(&ctx, 20));
	sent = first_data(&ctx);
	CHECK(sent && !sent->hasAoA);

	CHECK(send_ack(&ctx, FIRST_SEQUENCE));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"3", 1));
	CHECK(drain(&ctx, 20));
	sent = first_data(&ctx);
	CHECK(sent && sent->hasAoA && (sent->aoa == FIRST_SEQUENCE + 1));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Once the 16 bit data sequence wraps, a cumulative ACK has to be compared with serial
 * arithmetic: a plain comparison keeps every outstanding packet and resends them all. */
static BOOL acknowledgements_survive_sequence_wraparound(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));

	/* send and acknowledge until the next data sequence is 0xFFFE. A batch is what the congestion
	 * window has room for, it starts at 10 and doubles with every batch that is acknowledged. */
	UINT16 next = FIRST_SEQUENCE;
	size_t window = 10;
	while (next != 0xFFFE)
	{
		const size_t batch = ((size_t)(0xFFFE - next) > window) ? window : (size_t)(0xFFFE - next);
		window = (window > 32) ? 64 : 2 * window;
		for (size_t x = 0; x < batch; x++)
			CHECK(rdpudp_send(ctx.udp, (const BYTE*)".", 1));
		CHECK(collect_data(&ctx, batch, 1000));
		next = (UINT16)(next + batch);
		CHECK(send_ack(&ctx, (UINT16)(next - 1)));
		CHECK(pump(&ctx));
	}

	/* 0xFFFE, 0xFFFF, 0x0000 and 0x0001 go out, the peer acknowledges up to 0x0000 */
	for (size_t x = 0; x < 4; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"w", 1));
	CHECK(collect_data(&ctx, 4, 1000));
	CHECK(send_ack(&ctx, 0x0000));
	CHECK(pump(&ctx));

	/* only 0x0001 is left to resend */
	Sleep(400);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(count_data(&ctx) == 1);
	const V3Packet* resent = first_data(&ctx);
	CHECK(resent && (resent->channelSeq == 0xFFFE - FIRST_SEQUENCE + 4));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* After a silence the peer may come back more than half the sequence space ahead, Windows used
 * 45000 numbers in a 25 s outage. Its AckOfAcks has to become the base then: taking its numbers
 * for old ones, the client would acknowledge one the peer never sent. */
static BOOL ack_of_acks_resyncs_after_a_silence(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == FIRST_SEQUENCE));

	/* two keepalive intervals without a datagram: no acknowledgement of the old position. One that
	 * makes no sense, the reserved bit of its prefix is set, does not interrupt the silence. */
	Sleep(4000);
	const BYTE garbage[8] = { 0, 0, 0, 0, 0, 0, 0, 0x01 };
	CHECK(server_send_raw(&ctx, garbage, sizeof(garbage)));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20)); /* the keepalive of the first interval repeats the acknowledgement */
	Sleep(4500);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx) == nullptr);

	/* a packet without AckOfAcks: still no acknowledgement, and nothing left due, or the
	 * tunnel thread would poll without waiting */
	const V3Out unannounced = { .dummy = TRUE,
		                        .hasData = TRUE,
		                        .dataSeq = FIRST_SEQUENCE + 1,
		                        .payload = (const BYTE*)"x",
		                        .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &unannounced));
	CHECK(pump(&ctx));
	CHECK(pump(&ctx));
	CHECK(rdpudp_get_timeout(ctx.udp) > 0);
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx) == nullptr);

	/* The server may have nothing to announce for a long time. It still has to hear from the
	 * client every few seconds, or it takes the client for gone after 16. */
	for (size_t x = 0; x < 2; x++)
	{
		Sleep(4100);
		CHECK(pump(&ctx));
		CHECK(drain(&ctx, 20));
		CHECK(ctx.seenCount > 0);
		CHECK(last_ack(&ctx) == nullptr);
		CHECK(send_ack(&ctx, FIRST_SEQUENCE - 1)); /* alive, and not a word on its position */
		CHECK(pump(&ctx));
	}

	const UINT16 ahead = (UINT16)(FIRST_SEQUENCE + 45000);
	const V3Out out = { .hasAoA = TRUE,
		                .aoa = ahead,
		                .hasData = TRUE,
		                .dataSeq = ahead,
		                .channelSeq = 2,
		                .payload = (const BYTE*)"b",
		                .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &out));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "ab"));
	CHECK(drain(&ctx, 20));
	ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == ahead));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Through a 2 s outage Windows went on sending at 20000 packets/s and used 42500 sequence numbers,
 * more than half the space: its next packets look old to us. Acknowledging our own position then
 * names numbers it has not sent, and Windows ends the connection. Each such packet is
 * acknowledged on its own instead, and its chunk is kept. The numbers are those of the capture. */
static BOOL packets_past_a_wrap_are_acknowledged_on_their_own(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	/* 23006 below our position as serial arithmetic sees it, 42530 ahead in fact: a run of
	 * 100 such packets, 70 carrying chunks and 30 dummies */
	const UINT16 wrapped = (UINT16)(FIRST_SEQUENCE + 1 + 42530);
	const size_t total = 100;
	char expected[80] = "a";
	for (size_t x = 0; x < total; x++)
	{
		const UINT16 seq = (UINT16)(wrapped + x);
		if (x < 70)
		{
			const char text[2] = { (char)('A' + (x % 26)), '\0' };
			expected[x + 1] = text[0];
			CHECK(send_data_aoa(&ctx, seq, (UINT16)(2 + x), text, (UINT16)(wrapped - 6976)));
		}
		else
		{
			const V3Out dummy = { .dummy = TRUE,
				                  .hasData = TRUE,
				                  .dataSeq = seq,
				                  .channelSeq = 0,
				                  .payload = (const BYTE*)"x",
				                  .payloadLength = 1 };
			CHECK(server_send_v3(&ctx, &dummy));
		}
		if ((x % 10) == 9)
			CHECK(pump(&ctx));
	}
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, expected));

	/* the ACK vectors report exactly the run, nothing names our old position */
	CHECK(drain(&ctx, 50));
	BOOL reported[100] = WINPR_C_ARRAY_INIT;
	size_t vectors = 0;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		CHECK(!(p->flags & V3_ACK) || (p->ack != FIRST_SEQUENCE));
		if (!(p->flags & V3_ACKVEC))
			continue;
		vectors++;
		size_t pos = (UINT16)(p->vecBase - wrapped);
		for (size_t y = 0; y < p->vecLength; y++)
		{
			/* run-length entries of received packets only */
			CHECK((p->vec[y] & 0xC0) == 0xC0);
			for (size_t z = 0; z < (p->vec[y] & 0x3F); z++)
			{
				CHECK(pos < total);
				reported[pos++] = TRUE;
			}
		}
	}
	for (size_t x = 0; x < total; x++)
		CHECK(reported[x]);
	/* batched like any acknowledgement, not one per packet */
	CHECK(vectors < total / 4);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An ACK that rode on our data before a jump of the peer's numbers is not repeated after it,
 * where it would name a number the peer did not send. */
static BOOL piggybacked_ack_is_not_repeated_after_a_jump(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the peer lets our acknowledgements wait 200 ms, so our data carries the ACK */
	const V3Out first = { .hasDelayAck = TRUE,
		                  .maxDelayedAcks = 8,
		                  .delayedAckTimeout = 200,
		                  .hasData = TRUE,
		                  .dataSeq = FIRST_SEQUENCE,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"a",
		                  .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &first));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && (sent->flags & V3_ACK) && (sent->ack == FIRST_SEQUENCE));
	CHECK(send_ack(&ctx, sent->dataSeq));

	/* the peer's numbers jump past half the space */
	const UINT16 wrapped = (UINT16)(FIRST_SEQUENCE + 1 + 42530);
	for (size_t x = 0; x < 10; x++)
		CHECK(send_data_aoa(&ctx, (UINT16)(wrapped + x), (UINT16)(2 + x), "b",
		                    (UINT16)(wrapped - 6976)));
	CHECK(pump(&ctx));
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	BOOL vector = FALSE;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		CHECK(!(p->flags & V3_ACK) || (p->ack != FIRST_SEQUENCE));
		if (p->flags & V3_ACKVEC)
			vector = TRUE;
	}
	CHECK(vector);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A server that sends nothing yet hears from the client all the same. There is nothing to
 * acknowledge, so the datagram names none of the server's numbers. */
static BOOL keepalives_start_before_the_first_data(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(ctx.seenCount == 0);
	Sleep(4100);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(ctx.seenCount == 1);
	const V3Packet* p = &ctx.seen[0];
	CHECK((p->flags & (V3_ACK | V3_ACKVEC | V3_DATA)) == 0);
	CHECK((p->flags & V3_DELAYACKINFO) && p->hasAoA && (p->aoa == FIRST_SEQUENCE));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* [MS-RDPEUDP] 3.1.1.4.1, [MS-RDPEUDP2] 3.1.1.2.3: three later packets make a missing one lost. It
 * is sent again right then, under a new number and without waiting for the retransmit timer. */
static BOOL overtaken_packet_is_resent_at_once(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	for (size_t x = 0; x < 5; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(collect_data(&ctx, 5, 1000));
	const UINT64 start = GetTickCount64();

	/* the second one is missing, two later ones could as well have overtaken it on the way */
	CHECK(send_ack_map(&ctx, FIRST_SEQUENCE, 0x0D));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 50));
	CHECK(count_data(&ctx) == 0);

	/* reported again, with the third */
	CHECK(send_ack_map(&ctx, FIRST_SEQUENCE + 1, 0x0E));
	CHECK(pump(&ctx));
	CHECK(collect_data(&ctx, 1, 100));
	CHECK(GetTickCount64() - start < 250); /* the timer takes 300 ms at least */
	const V3Packet* p = first_data(&ctx);
	CHECK(p && (p->channelSeq == 2) && (p->dataSeq == FIRST_SEQUENCE + 5));
	CHECK(p->hasAoA && (p->aoa == FIRST_SEQUENCE + 5));

	/* the old number is still missing in the next vectors, the packet is not sent once more */
	CHECK(send_ack_map(&ctx, FIRST_SEQUENCE + 1, 0x0E));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 50));
	CHECK(count_data(&ctx) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* [MS-RDPEUDP] 3.1.6.1: the retransmit timeout is twice the round trip. The SYN exchange measures
 * it, so the very first packet on a slow path is not sent twice. */
static BOOL syn_round_trip_sets_the_timeout(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_rtt(&ctx, 400));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(collect_data(&ctx, 1, 100));
	CHECK(drain(&ctx, 650));
	CHECK(count_data(&ctx) == 0);
	CHECK(collect_data(&ctx, 1, 500));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A round trip that grew past the timeout costs the packets that measure it, and no others. */
static BOOL grown_round_trip_is_learnt_from_a_resend(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(collect_data(&ctx, 1, 100));
	CHECK(collect_data(&ctx, 1, 500)); /* the resend, 300 ms later */
	const UINT16 resent = ctx.seen[0].dataSeq;
	CHECK(resent == FIRST_SEQUENCE + 1);
	CHECK(drain(&ctx, 400));
	CHECK(count_data(&ctx) == 0);
	CHECK(send_ack(&ctx, resent)); /* 400 ms after the resend */
	CHECK(pump(&ctx));

	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"y", 1));
	CHECK(collect_data(&ctx, 1, 100));
	CHECK(drain(&ctx, 600));
	CHECK(count_data(&ctx) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The client starts with a small window and doubles it with every window that arrives, up to 64. */
static BOOL congestion_window_opens_with_acknowledgements(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	for (size_t x = 0; x < 300; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(rdpudp_send_blocked(ctx.udp));

	const size_t windows[] = { INITIAL_WINDOW, 20, 40, 64, 64 };
	UINT16 next = FIRST_SEQUENCE;
	for (size_t x = 0; x < ARRAYSIZE(windows); x++)
	{
		CHECK(collect_data(&ctx, windows[x], 100));
		CHECK(drain(&ctx, 20));
		CHECK(count_data(&ctx) == 0);
		next = (UINT16)(next + windows[x]);
		CHECK(send_ack(&ctx, (UINT16)(next - 1)));
		CHECK(pump(&ctx));
	}
	/* 38 are waiting on the path to 300, none in front of it */
	CHECK(!rdpudp_send_blocked(ctx.udp));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A loss halves the window, once however many packets of it are gone, and not below the one a
 * connection starts with. */
static BOOL loss_halves_the_window_once(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	for (size_t x = 0; x < 200; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(collect_data(&ctx, INITIAL_WINDOW, 100));
	CHECK(send_ack(&ctx, FIRST_SEQUENCE + 9));
	CHECK(pump(&ctx));
	CHECK(collect_data(&ctx, 20, 100));
	CHECK(send_ack(&ctx, FIRST_SEQUENCE + 29));
	CHECK(pump(&ctx));
	CHECK(collect_data(&ctx, 40, 100));

	/* 40 are out, from chunk 31 on, the first and the third are lost. The five that arrived open
	 * the window to 45, the loss leaves 22 of it. 33 are still on the path, so only the first lost
	 * one goes out. */
	CHECK(send_ack_map(&ctx, FIRST_SEQUENCE + 30, 0x7A));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK((count_data(&ctx) == 1) && (first_data(&ctx)->channelSeq == 31));

	/* 12 more arrive and leave 22 on the path, which is all the window takes */
	const BYTE some[] = { 0x7A, 0x80 | 0x40 | 12 };
	const V3Out more = {
		.hasVector = TRUE, .vecBase = FIRST_SEQUENCE + 30, .vec = some, .vecLength = sizeof(some)
	};
	CHECK(server_send_v3(&ctx, &more));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(count_data(&ctx) == 0);

	/* two more: the other lost one goes first */
	const BYTE rest[] = { 0x7A, 0x80 | 0x40 | 14 };
	const V3Out last = {
		.hasVector = TRUE, .vecBase = FIRST_SEQUENCE + 30, .vec = rest, .vecLength = sizeof(rest)
	};
	CHECK(server_send_v3(&ctx, &last));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK((count_data(&ctx) == 2) && (first_data(&ctx)->channelSeq == 33));
	CHECK(ctx.seen[1].channelSeq == 71);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Nothing came back for a whole timeout: one packet tries the path, not the whole window. */
static BOOL timeout_closes_the_window(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	for (size_t x = 0; x < INITIAL_WINDOW; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(collect_data(&ctx, INITIAL_WINDOW, 100));
	CHECK(collect_data(&ctx, 1, 500));
	CHECK(ctx.seen[0].channelSeq == 1);
	UINT16 next = ctx.seen[0].dataSeq;
	CHECK(drain(&ctx, 100));
	CHECK(count_data(&ctx) == 0);

	/* it opens again with what gets through, the oldest go first */
	UINT16 channel = 2;
	UINT16 aoa = ctx.seen[0].aoa;
	UINT16 arrived = 1; /* packets that end at next */
	for (size_t expected = 2; channel <= INITIAL_WINDOW; expected *= 2)
	{
		/* all of the old numbers are missing, from the AckOfAcks on */
		const BYTE vec[] = { (BYTE)(0x80 | (next + 1 - arrived - aoa)), (BYTE)(0xC0 | arrived) };
		const V3Out out = {
			.hasVector = TRUE, .vecBase = aoa, .vec = vec, .vecLength = sizeof(vec)
		};
		CHECK(server_send_v3(&ctx, &out));
		CHECK(pump(&ctx));
		CHECK(drain(&ctx, 20));
		const size_t left = INITIAL_WINDOW + 1u - channel;
		CHECK(count_data(&ctx) == ((left < expected) ? left : expected));
		arrived = 0;
		for (size_t x = 0; x < ctx.seenCount; x++)
		{
			CHECK(ctx.seen[x].hasData && (ctx.seen[x].channelSeq == channel));
			channel++;
			arrived++;
			next = ctx.seen[x].dataSeq;
			aoa = ctx.seen[x].aoa;
		}
	}
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* After an outage the timeout has doubled a few times. The first datagram from the server shows
 * that the path is back, and what waits goes out then. */
static BOOL end_of_an_outage_resends_at_once(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	/* 0, 300, 900 and 2100 ms, the next one would be at 4100 */
	CHECK(collect_data(&ctx, 4, 1500));
	CHECK(drain(&ctx, 700));
	CHECK(count_data(&ctx) == 0);
	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(collect_data(&ctx, 1, 100));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A path that loses a fifth of the datagrams in both directions, at random, and a server that
 * acknowledges the way [MS-RDPEUDP2] 3.1.5.2 asks for. Whatever the client makes of the losses,
 * every chunk has to arrive: one taken for acknowledged that was not would be gone for good. */
static BOOL every_chunk_gets_through_a_lossy_path(void)
{
	enum
	{
		CHUNKS = 600
	};
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	BOOL* packets = calloc(0x10000, sizeof(BOOL));
	BOOL arrived[CHUNKS + 1] = WINPR_C_ARRAY_INIT;
	UINT32 random = 4711; /* a fixed sequence of losses, the timing still differs */
	size_t missing = CHUNKS;
	UINT16 base = FIRST_SEQUENCE;
	UINT16 highest = FIRST_SEQUENCE - 1;
	const UINT64 start = GetTickCount64();

	CHECK(packets);
	CHECK(ctx_connect(&ctx));
	for (size_t x = 0; x < CHUNKS; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));

	while (missing > 0)
	{
		CHECK(GetTickCount64() - start < 60000);
		CHECK(pump(&ctx));
		BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
		size_t length = 0;
		while ((length = server_recv(&ctx, buffer, sizeof(buffer), 0)) > 0)
		{
			V3Packet p = WINPR_C_ARRAY_INIT;
			CHECK(parse_v3(buffer, length, &p));
			random = random * 1103515245u + 12345u;
			if (!p.hasData || (((random >> 16) % 5) == 0))
				continue;
			CHECK((p.channelSeq > 0) && (p.channelSeq <= CHUNKS));
			if (!arrived[p.channelSeq])
				missing--;
			arrived[p.channelSeq] = TRUE;
			packets[p.dataSeq] = TRUE;
			if (p.dataSeq > highest)
				highest = p.dataSeq;
			if (p.hasAoA && (p.aoa > base))
				base = p.aoa;
			while (packets[base])
				base++;

			random = random * 1103515245u + 12345u;
			if (((random >> 16) % 5) == 0)
				continue;
			if (base > highest)
			{
				CHECK(send_ack(&ctx, (UINT16)(base - 1)));
				continue;
			}
			BYTE vec[60] = WINPR_C_ARRAY_INIT;
			size_t count = 0;
			for (UINT32 seq = base; (seq <= highest) && (count < sizeof(vec)); seq += 7)
			{
				for (UINT32 bit = 0; bit < 7; bit++)
				{
					if ((seq + bit <= highest) && packets[seq + bit])
						vec[count] |= (BYTE)(1 << bit);
				}
				count++;
			}
			const V3Out out = {
				.hasVector = TRUE, .vecBase = base, .vec = vec, .vecLength = count
			};
			CHECK(server_send_v3(&ctx, &out));
		}
	}
	rc = TRUE;
fail:
	free(packets);
	ctx_free(&ctx);
	return rc;
}

/* Whatever the server asks for, an acknowledgement does not wait for long. */
static BOOL delayed_ack_is_bounded(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	const V3Out out = { .hasDelayAck = TRUE,
		                .maxDelayedAcks = 15,
		                .delayedAckTimeout = 60000,
		                .hasData = TRUE,
		                .dataSeq = FIRST_SEQUENCE,
		                .channelSeq = 1,
		                .payload = (const BYTE*)"a",
		                .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &out));
	CHECK(drain(&ctx, 400));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == FIRST_SEQUENCE));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* [MS-RDPEUDP] 3.1.5.4.1: three to five retransmissions of the SYN. The later ones are as small as
 * the protocol allows, for a path that does not take the large ones. */
static BOOL syn_is_retransmitted_five_times(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, TRUE, &syn));
	CHECK(syn.length == SYN_LENGTH);
	size_t large = 1;
	size_t small = 0;
	const UINT64 start = GetTickCount64();
	while (pump(&ctx))
	{
		CHECK(GetTickCount64() - start < 10000);
		BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
		const size_t length = server_recv(&ctx, buffer, sizeof(buffer), 0);
		if (length == 0)
			continue;
		wStream sbuffer = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuffer, buffer, length);
		CHECK((length == SYN_LENGTH) || (length == SMALL_SYN_LENGTH));
		Stream_Seek(s, 8);
		CHECK(Stream_Get_UINT32_BE(s) == syn.initialSequence);
		CHECK(Stream_Get_UINT16_BE(s) == length); /* uUpStreamMtu */
		CHECK(Stream_Get_UINT16_BE(s) == length); /* uDownStreamMtu */
		if (length == SYN_LENGTH)
			large++;
		else
			small++;
	}
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_FAILED);
	CHECK((large == 3) && (small == 3));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Nothing listens on the port: the ICMP errors end the setup before the SYNs run out. */
static BOOL closed_port_ends_the_setup(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, TRUE, &syn));
	closesocket(ctx.server);
	ctx.server = INVALID_SOCKET;
	const UINT64 start = GetTickCount64();
	while (pump(&ctx))
		CHECK(GetTickCount64() - start < 2500);
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_FAILED);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The datagrams have to fit both directions, and a value outside of 1132 to 1232 is no reason to
 * send larger or smaller ones than that. */
static BOOL mtu_is_the_smaller_of_both(void)
{
	static const struct
	{
		UINT16 up;
		UINT16 down;
		UINT16 mtu;
	} mtus[] = { { 1232, 1232, 1232 }, { 1232, 1132, 1132 }, { 1132, 1232, 1132 },
		         { 1200, 1180, 1180 }, { 1500, 1500, 1232 }, { 0, 1232, 1132 } };
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	size_t largest = 0;
	for (size_t x = 0; x < ARRAYSIZE(mtus); x++)
	{
		SynInfo syn = WINPR_C_ARRAY_INIT;
		CHECK(ctx_start(&ctx, TRUE, &syn));
		CHECK(send_syn_ack_ex(&ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_3, 64, mtus[x].up,
		                      mtus[x].down));
		CHECK(wait_established(&ctx, RDPUDP_PROTOCOL_VERSION_3));
		const size_t max = rdpudp_get_max_payload(ctx.udp);
		if (x == 0)
			largest = max;
		CHECK(max == largest - (SYN_LENGTH - mtus[x].mtu));
		ctx_free(&ctx);
	}
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Version 2                                                                                 */
/* ---------------------------------------------------------------------------------------- */

/* [MS-RDPEUDP] 3.1.1.7: a window of 0 takes nothing, until a later datagram opens it. */
static BOOL v2_closed_window_stops_the_sender(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx, 0));
	for (size_t x = 0; x < 8; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain_v2(&ctx, 400));
	CHECK(count_data_v2(&ctx) == 0);

	const V2Out open = { .sourceAck = ctx.initialSequence, .window = 3 };
	CHECK(server_send_v2(&ctx, &open));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 50));
	CHECK(count_data_v2(&ctx) == 3);

	/* The window counts from the oldest one that is missing: with the third acknowledged, a fourth
	 * would be outside of it. */
	const BYTE third[] = { 0xC1, 0x00 };
	const V2Out ack = {
		.sourceAck = ctx.initialSequence + 3, .window = 3, .vec = third, .vecLength = sizeof(third)
	};
	CHECK(server_send_v2(&ctx, &ack));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 50));
	CHECK(count_data_v2(&ctx) == 0);

	const BYTE all[] = { 0x02 };
	const V2Out ackAll = {
		.sourceAck = ctx.initialSequence + 3, .window = 3, .vec = all, .vecLength = sizeof(all)
	};
	CHECK(server_send_v2(&ctx, &ackAll));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 50));
	CHECK(count_data_v2(&ctx) == 3);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Versions 1 and 2 resend under the same source number, with a new coded one. */
static BOOL v2_overtaken_packet_is_resent_at_once(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx, 64));
	for (size_t x = 0; x < 4; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain_v2(&ctx, 20));
	CHECK(count_data_v2(&ctx) == 4);
	const UINT32 first = data_v2(&ctx, 0)->source;
	CHECK(first == ctx.initialSequence + 1);

	const BYTE vec[] = { 0xC0, 0x02 }; /* the first is missing, three later ones are not */
	const V2Out ack = {
		.sourceAck = first + 3, .window = 64, .vec = vec, .vecLength = sizeof(vec)
	};
	CHECK(server_send_v2(&ctx, &ack));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 50));
	CHECK(count_data_v2(&ctx) == 1);
	const V2Packet* p = data_v2(&ctx, 0);
	CHECK((p->source == first) && (p->coded == ctx.initialSequence + 5));
	CHECK(p->flags & FLAG_CWR);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* [MS-RDPEUDP] 3.1.1.8: a CN slows the sender down and is answered with one CWR. What the server
 * sent before it can have seen that CWR does not slow it down again. */
static BOOL v2_congestion_notification_is_answered(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx, 64));
	const V2Out cn = { .sourceAck = ctx.initialSequence, .window = 64, .flags = FLAG_CN };
	CHECK(server_send_v2(&ctx, &cn));
	CHECK(pump(&ctx));
	for (size_t x = 0; x < 64; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain_v2(&ctx, 20));
	CHECK(count_data_v2(&ctx) == INITIAL_WINDOW / 2);
	CHECK(data_v2(&ctx, 0)->flags & FLAG_CWR);
	for (size_t x = 1; x < INITIAL_WINDOW / 2; x++)
		CHECK(!(data_v2(&ctx, x)->flags & FLAG_CWR));

	/* a repeated CN from before: the window stays, everything acknowledged is replaced */
	Sleep(20);
	CHECK(server_send_v2(&ctx, &cn));
	CHECK(pump(&ctx));
	const BYTE all[] = { INITIAL_WINDOW / 2 - 1 };
	const V2Out ack = { .sourceAck = ctx.initialSequence + INITIAL_WINDOW / 2,
		                .window = 64,
		                .vec = all,
		                .vecLength = sizeof(all) };
	CHECK(server_send_v2(&ctx, &ack));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 20));
	CHECK(count_data_v2(&ctx) >= INITIAL_WINDOW / 2);
	for (size_t x = 0; x < count_data_v2(&ctx); x++)
		CHECK(!(data_v2(&ctx, x)->flags & FLAG_CWR));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL v2_send_source(TestCtx* ctx, UINT32 offset, UINT16 flags)
{
	const V2Out out = { .sourceAck = ctx->initialSequence,
		                .window = 64,
		                .flags = flags,
		                .hasData = TRUE,
		                .source = PEER_INITIAL_SEQUENCE + offset };
	return server_send_v2(ctx, &out);
}

/* The receiving side of the same: CN from the third packet past a hole on, until CWR arrives. */
static BOOL v2_loss_is_notified_until_cwr(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx, 64));
	CHECK(drain_v2(&ctx, 20));

	/* 2 is missing */
	static const UINT32 before[] = { 1, 3, 4 };
	for (size_t x = 0; x < ARRAYSIZE(before); x++)
	{
		CHECK(v2_send_source(&ctx, before[x], 0));
		CHECK(pump(&ctx));
		CHECK(drain_v2(&ctx, 20));
		CHECK((ctx.seen2Count > 0) && !(ctx.seen2[ctx.seen2Count - 1].flags & FLAG_CN));
	}
	for (UINT32 x = 5; x < 7; x++)
	{
		CHECK(v2_send_source(&ctx, x, 0));
		CHECK(pump(&ctx));
		CHECK(drain_v2(&ctx, 20));
		CHECK((ctx.seen2Count > 0) && (ctx.seen2[ctx.seen2Count - 1].flags & FLAG_CN));
	}
	const V2Packet* p = &ctx.seen2[ctx.seen2Count - 1];
	CHECK(p->sourceAck == PEER_INITIAL_SEQUENCE + 6);
	CHECK((p->vecLength == 3) && (p->vec[0] == 0x00) && (p->vec[1] == 0xC0) && (p->vec[2] == 0x03));

	/* the peer reacted, the hole is still there and is not notified again */
	for (UINT32 x = 7; x < 9; x++)
	{
		CHECK(v2_send_source(&ctx, x, (x == 7) ? FLAG_CWR : 0));
		CHECK(pump(&ctx));
		CHECK(drain_v2(&ctx, 20));
		CHECK((ctx.seen2Count > 0) && !(ctx.seen2[ctx.seen2Count - 1].flags & FLAG_CN));
	}
	CHECK(v2_send_source(&ctx, 2, 0));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "dddddddd"));

	/* the next loss is */
	for (UINT32 x = 10; x < 13; x++)
		CHECK(v2_send_source(&ctx, x, 0));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 20));
	CHECK((ctx.seen2Count > 0) && (ctx.seen2[ctx.seen2Count - 1].flags & FLAG_CN));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An ACK vector may describe far more numbers than are waiting. Those around them are skipped. */
static BOOL v2_long_ack_vector_acknowledges_only_what_was_sent(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx, 64));
	for (size_t x = 0; x < 3; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain_v2(&ctx, 20));
	CHECK(count_data_v2(&ctx) == 3);

	/* runs of 64 received before the first one, then: received, missing, received */
	BYTE vec[53] = WINPR_C_ARRAY_INIT;
	memset(vec, 0x3F, 50);
	vec[50] = 0x00;
	vec[51] = 0xC0;
	vec[52] = 0x00;
	const V2Out ack = {
		.sourceAck = ctx.initialSequence + 3, .window = 64, .vec = vec, .vecLength = sizeof(vec)
	};
	CHECK(server_send_v2(&ctx, &ack));
	CHECK(pump(&ctx));
	CHECK(drain_v2(&ctx, 400));
	CHECK(count_data_v2(&ctx) == 1);
	CHECK(data_v2(&ctx, 0)->source == ctx.initialSequence + 2);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

typedef struct
{
	const char* name;
	BOOL (*fn)(void);
} TestCase;

static const TestCase cases[] = {
	{ "syn_offers_version_3_with_the_cookie_hash", syn_offers_version_3_with_the_cookie_hash },
	{ "syn_offers_version_2_without_a_cookie_hash", syn_offers_version_2_without_a_cookie_hash },
	{ "dummy_packets_are_acknowledged_but_not_delivered",
	  dummy_packets_are_acknowledged_but_not_delivered },
	{ "retransmission_is_reordered_back_into_the_stream",
	  retransmission_is_reordered_back_into_the_stream },
	{ "ack_of_acks_advances_the_window_without_touching_the_stream",
	  ack_of_acks_advances_the_window_without_touching_the_stream },
	{ "ack_of_acks_past_its_own_packet_keeps_the_chunk",
	  ack_of_acks_past_its_own_packet_keeps_the_chunk },
	{ "ack_of_acks_past_its_own_packet_gets_no_ack_vector",
	  ack_of_acks_past_its_own_packet_gets_no_ack_vector },
	{ "ack_of_acks_far_past_its_own_packet_keeps_the_chunk",
	  ack_of_acks_far_past_its_own_packet_keeps_the_chunk },
	{ "late_packet_behind_the_window_fills_the_hole",
	  late_packet_behind_the_window_fills_the_hole },
	{ "retransmitted_packets_are_acknowledged_again",
	  retransmitted_packets_are_acknowledged_again },
	{ "ack_vector_is_not_lost_to_outgoing_data", ack_vector_is_not_lost_to_outgoing_data },
	{ "retransmitted_channel_data_is_not_delivered_twice",
	  retransmitted_channel_data_is_not_delivered_twice },
	{ "gap_produces_an_ack_vector_rather_than_a_cumulative_ack",
	  gap_produces_an_ack_vector_rather_than_a_cumulative_ack },
	{ "ack_advertises_the_largest_window", ack_advertises_the_largest_window },
	{ "channel_sequence_wraps_past_zero", channel_sequence_wraps_past_zero },
	{ "real_server_ack_with_delayed_acks_and_data", real_server_ack_with_delayed_acks_and_data },
	{ "ack_of_acks_reports_the_oldest_unacknowledged_packet",
	  ack_of_acks_reports_the_oldest_unacknowledged_packet },
	{ "acknowledgements_survive_sequence_wraparound",
	  acknowledgements_survive_sequence_wraparound },
	{ "ack_of_acks_resyncs_after_a_silence", ack_of_acks_resyncs_after_a_silence },
	{ "packets_past_a_wrap_are_acknowledged_on_their_own",
	  packets_past_a_wrap_are_acknowledged_on_their_own },
	{ "piggybacked_ack_is_not_repeated_after_a_jump",
	  piggybacked_ack_is_not_repeated_after_a_jump },
	{ "keepalives_start_before_the_first_data", keepalives_start_before_the_first_data },
	{ "overtaken_packet_is_resent_at_once", overtaken_packet_is_resent_at_once },
	{ "syn_round_trip_sets_the_timeout", syn_round_trip_sets_the_timeout },
	{ "grown_round_trip_is_learnt_from_a_resend", grown_round_trip_is_learnt_from_a_resend },
	{ "congestion_window_opens_with_acknowledgements",
	  congestion_window_opens_with_acknowledgements },
	{ "loss_halves_the_window_once", loss_halves_the_window_once },
	{ "timeout_closes_the_window", timeout_closes_the_window },
	{ "end_of_an_outage_resends_at_once", end_of_an_outage_resends_at_once },
	{ "every_chunk_gets_through_a_lossy_path", every_chunk_gets_through_a_lossy_path },
	{ "delayed_ack_is_bounded", delayed_ack_is_bounded },
	{ "syn_is_retransmitted_five_times", syn_is_retransmitted_five_times },
	{ "closed_port_ends_the_setup", closed_port_ends_the_setup },
	{ "mtu_is_the_smaller_of_both", mtu_is_the_smaller_of_both },
	{ "v2_closed_window_stops_the_sender", v2_closed_window_stops_the_sender },
	{ "v2_overtaken_packet_is_resent_at_once", v2_overtaken_packet_is_resent_at_once },
	{ "v2_congestion_notification_is_answered", v2_congestion_notification_is_answered },
	{ "v2_loss_is_notified_until_cwr", v2_loss_is_notified_until_cwr },
	{ "v2_long_ack_vector_acknowledges_only_what_was_sent",
	  v2_long_ack_vector_acknowledges_only_what_was_sent },
};

int TestRdpUdp(int argc, char* argv[])
{
	const char* only = (argc > 1) ? argv[1] : nullptr; /* the name of one case */

	WSADATA wsaData = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
		return -1;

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

	WSACleanup();
	return rc;
}
