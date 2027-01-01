/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * UDP multitransport tunnel unit test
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

/* The client side of [MS-RDPEMT] against a server played by the test: RDP-UDP version 3 over a
 * loopback socket, a TLS session inside it, and the tunnel inside that. The client runs its own
 * thread as in a session, the server runs on the thread of the test. The transport itself is tested
 * in TestRdpUdp.c, so this server neither loses nor resends anything. */

#include <stdio.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <winpr/wtypes.h>
#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>
#include <winpr/wlog.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "../../crypto/certificate.h"
#include "../rdpemt.h"

#define TAG "com.freerdp.core.test.rdpemt"

/* [MS-RDPEUDP2] 2.2.1.1 Flags */
#define V3_ACK 0x001
#define V3_DATA 0x004
#define V3_ACKVEC 0x008
#define V3_AOA 0x010
#define V3_OVERHEADSIZE 0x040
#define V3_DELAYACKINFO 0x100

#define FIRST_SEQUENCE 100
#define REQUEST_ID 0x12345678
#define MAX_CHUNK 1000
#define TUNNEL_DATA 0x02

#define CHECK(cond)                                                                        \
	do                                                                                     \
	{                                                                                      \
		if (!(cond))                                                                       \
		{                                                                                  \
			(void)fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
			goto fail;                                                                     \
		}                                                                                  \
	} while (0)

typedef struct
{
	/* the client */
	rdpEmt* emt;
	freerdp* instance;
	LONG ready; /* events seen, Interlocked functions only */
	LONG failed;
	LONG writable;
	LONG dataLength;

	/* the server */
	SOCKET socket;
	struct sockaddr_in address;
	BOOL connected;
	BOOL silent; /* reads what arrives, and answers nothing */
	SSL_CTX* sslCtx;
	SSL* ssl;
	BIO* in;
	BIO* out;
	UINT16 dataSeq;
	UINT16 channelSeq;
	UINT16 expected; /* the next channel sequence number of the client */
	UINT16 highest;  /* the newest data sequence number of the client */
	BOOL ackPending;
	wStream* plain; /* what the client sent through the tunnel, up to the position */
} TestCtx;

static const BYTE securityCookie[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

static LONG counter(LONG* value)
{
	return InterlockedCompareExchange(value, 0, 0);
}

static void on_event(void* custom, WINPR_ATTR_UNUSED rdpEmt* emt, RDPEMT_EVENT event,
                     WINPR_ATTR_UNUSED const BYTE* data, size_t length)
{
	TestCtx* ctx = custom;
	switch (event)
	{
		case RDPEMT_EVENT_READY:
			(void)InterlockedIncrement(&ctx->ready);
			break;
		case RDPEMT_EVENT_FAILED:
			(void)InterlockedIncrement(&ctx->failed);
			break;
		case RDPEMT_EVENT_WRITABLE:
			(void)InterlockedIncrement(&ctx->writable);
			break;
		case RDPEMT_EVENT_DATA:
			(void)InterlockedExchangeAdd(&ctx->dataLength, (LONG)length);
			break;
		case RDPEMT_EVENT_AUTODETECT_REQUEST:
		default:
			break;
	}
}

/* ---------------------------------------------------------------------------------------- */
/* The server                                                                                */
/* ---------------------------------------------------------------------------------------- */

static BOOL server_certificate(SSL_CTX* sslCtx)
{
	BOOL rc = FALSE;
	EVP_PKEY* key = nullptr;
	X509* x509 = X509_new();
	EVP_PKEY_CTX* pkey = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
	if (!x509 || !pkey)
		goto fail;
	if ((EVP_PKEY_keygen_init(pkey) <= 0) || (EVP_PKEY_CTX_set_rsa_keygen_bits(pkey, 2048) <= 0) ||
	    (EVP_PKEY_keygen(pkey, &key) <= 0))
		goto fail;
	if (!ASN1_INTEGER_set(X509_get_serialNumber(x509), 1) ||
	    !X509_gmtime_adj(X509_getm_notBefore(x509), -3600) ||
	    !X509_gmtime_adj(X509_getm_notAfter(x509), 3600) || !X509_set_pubkey(x509, key))
		goto fail;
	X509_NAME* name = X509_get_subject_name(x509);
	if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const BYTE*)"localhost", -1, -1,
	                                0) ||
	    !X509_set_issuer_name(x509, name) || (X509_sign(x509, key, EVP_sha256()) == 0))
		goto fail;
	rc = (SSL_CTX_use_certificate(sslCtx, x509) == 1) && (SSL_CTX_use_PrivateKey(sslCtx, key) == 1);
fail:
	EVP_PKEY_CTX_free(pkey);
	EVP_PKEY_free(key);
	X509_free(x509);
	return rc;
}

/* The public key of the server the way the client remembers it from the main connection. */
static BYTE* server_public_key(const TestCtx* ctx, DWORD* length)
{
	BYTE* key = nullptr;
	rdpCertificate* cert =
	    freerdp_certificate_new_from_x509(SSL_CTX_get0_certificate(ctx->sslCtx), nullptr);
	if (cert && !freerdp_certificate_get_public_key(cert, &key, length))
		key = nullptr;
	freerdp_certificate_free(cert);
	return key;
}

static BOOL server_open(TestCtx* ctx)
{
	ctx->socket = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (ctx->socket == INVALID_SOCKET)
		return FALSE;
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (_bind(ctx->socket, (const struct sockaddr*)&addr, sizeof(addr)) != 0)
		return FALSE;
	socklen_t length = sizeof(ctx->address);
	if (_getsockname(ctx->socket, (struct sockaddr*)&ctx->address, &length) != 0)
		return FALSE;
	u_long arg = 1;
	if (_ioctlsocket(ctx->socket, FIONBIO, &arg) != 0)
		return FALSE;

	ctx->sslCtx = SSL_CTX_new(TLS_server_method());
	if (!ctx->sslCtx || !server_certificate(ctx->sslCtx))
		return FALSE;
	ctx->ssl = SSL_new(ctx->sslCtx);
	ctx->in = BIO_new(BIO_s_mem());
	ctx->out = BIO_new(BIO_s_mem());
	ctx->plain = Stream_New(nullptr, 4096);
	if (!ctx->ssl || !ctx->in || !ctx->out || !ctx->plain)
		return FALSE;
	SSL_set_bio(ctx->ssl, ctx->in, ctx->out);
	SSL_set_accept_state(ctx->ssl);
	ctx->dataSeq = FIRST_SEQUENCE;
	ctx->channelSeq = 1;
	ctx->expected = 1;
	return TRUE;
}

/* The answer to the SYN, which selects version 3. */
static BOOL server_accept(TestCtx* ctx, const BYTE* syn, size_t length,
                          const struct sockaddr_in* from)
{
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, syn, length);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 20))
		return FALSE;
	Stream_Seek(s, 8);
	const UINT32 initial = Stream_Get_UINT32_BE(s);
	if (_connect(ctx->socket, (const struct sockaddr*)from, sizeof(*from)) != 0)
		return FALSE;
	ctx->connected = TRUE;

	BYTE wire[20] = WINPR_C_ARRAY_INIT;
	s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Write_UINT32_BE(s, initial); /* snSourceAck */
	Stream_Write_UINT16_BE(s, 64);      /* uReceiveWindowSize */
	Stream_Write_UINT16_BE(s, 0x1005);  /* SYN, ACK, SYNEX */
	Stream_Write_UINT32_BE(s, 1);       /* snInitialSequenceNumber */
	Stream_Write_UINT16_BE(s, 1232);
	Stream_Write_UINT16_BE(s, 1232);
	Stream_Write_UINT16_BE(s, 1);      /* RDPUDP_VERSION_INFO_VALID */
	Stream_Write_UINT16_BE(s, 0x0101); /* version 3 */
	return _send(ctx->socket, (const char*)wire, sizeof(wire), 0) == sizeof(wire);
}

static BOOL server_send_packet(TestCtx* ctx, const BYTE* data, size_t length)
{
	BYTE wire[1232] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	UINT16 flags = ctx->ackPending ? V3_ACK : 0;
	if (length > 0)
		flags |= V3_DATA;
	Stream_Write_UINT8(s, 7 << 5); /* longer than 7 bytes */
	Stream_Write_UINT16(s, (UINT16)(flags | (15u << 12)));
	if (ctx->ackPending)
	{
		Stream_Write_UINT16(s, ctx->highest); /* SeqNum */
		Stream_Zero(s, 5);                    /* receivedTS, sendAckTimeGapInMs, numDelayedAcks */
		ctx->ackPending = FALSE;
	}
	if (length > 0)
	{
		Stream_Write_UINT16(s, ctx->dataSeq);
		Stream_Write_UINT16(s, ctx->channelSeq);
		ctx->dataSeq++;
		ctx->channelSeq++;
		Stream_Write(s, data, length);
	}
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	const int size = (int)Stream_GetPosition(s);
	return _send(ctx->socket, (const char*)wire, size, 0) == size;
}

/* Passes one packet of the client to the TLS session. */
static BOOL server_receive(TestCtx* ctx, BYTE* wire, size_t length)
{
	if (length < 8)
		return FALSE;
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, wire + 1, length - 1);
	const UINT16 flags = Stream_Get_UINT16(s);
	if (!(flags & V3_DATA))
		return TRUE;
	if (flags & V3_ACKVEC)
		return FALSE; /* nothing is lost, so nothing can be missing */
	size_t skip = 0;
	if (flags & V3_ACK)
	{
		if (!Stream_SafeSeek(s, 6) || !Stream_CheckAndLogRequiredLength(TAG, s, 1))
			return FALSE;
		skip = Stream_Get_UINT8(s) & 0x0F;
	}
	if (flags & V3_OVERHEADSIZE)
		skip += 1;
	if (flags & V3_DELAYACKINFO)
		skip += 3;
	if (flags & V3_AOA)
		skip += 2;
	if (!Stream_SafeSeek(s, skip) || !Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return FALSE;
	ctx->highest = Stream_Get_UINT16(s);
	ctx->ackPending = TRUE;
	if (Stream_Get_UINT16(s) != ctx->expected)
		return TRUE; /* sent again while the server was silent */
	ctx->expected++;
	const int size = (int)Stream_GetRemainingLength(s);
	return BIO_write(ctx->in, Stream_ConstPointer(s), size) == size;
}

/* One round of the server: reads what arrived, runs TLS, and answers. */
static BOOL server_run(TestCtx* ctx)
{
	BYTE buffer[2048] = WINPR_C_ARRAY_INIT;
	while (TRUE)
	{
		struct sockaddr_in from = WINPR_C_ARRAY_INIT;
		int fromLength = sizeof(from);
		const int rc = _recvfrom(ctx->socket, (char*)buffer, sizeof(buffer), 0,
		                         (struct sockaddr*)&from, &fromLength);
		if (rc <= 0)
			break;
		if (!ctx->connected)
		{
			if (!server_accept(ctx, buffer, (size_t)rc, &from))
				return FALSE;
			continue;
		}
		if (!server_receive(ctx, buffer, (size_t)rc))
			return FALSE;
	}
	if (!ctx->connected || ctx->silent)
		return TRUE;

	while (TRUE)
	{
		if (!Stream_EnsureRemainingCapacity(ctx->plain, 16384))
			return FALSE;
		const int rc = SSL_read(ctx->ssl, Stream_Pointer(ctx->plain), 16384);
		if (rc <= 0)
			break;
		Stream_Seek(ctx->plain, (size_t)rc);
	}
	while (BIO_ctrl_pending(ctx->out) > 0)
	{
		const int rc = BIO_read(ctx->out, buffer, MAX_CHUNK);
		if ((rc <= 0) || !server_send_packet(ctx, buffer, (size_t)rc))
			return FALSE;
	}
	return !ctx->ackPending || server_send_packet(ctx, nullptr, 0);
}

/* Runs the server until value has reached want, or timeoutMs passed. */
static BOOL server_run_until(TestCtx* ctx, LONG* value, LONG want, UINT32 timeoutMs)
{
	const UINT64 deadline = GetTickCount64() + timeoutMs;
	while (counter(value) < want)
	{
		if (!server_run(ctx) || (GetTickCount64() > deadline))
			return FALSE;
		Sleep(1);
	}
	return TRUE;
}

/* Runs the server until length bytes came through the tunnel. */
static BOOL server_run_until_received(TestCtx* ctx, size_t length, UINT32 timeoutMs)
{
	const UINT64 deadline = GetTickCount64() + timeoutMs;
	while (Stream_GetPosition(ctx->plain) < length)
	{
		if (!server_run(ctx) || (GetTickCount64() > deadline))
			return FALSE;
		Sleep(1);
	}
	return Stream_GetPosition(ctx->plain) == length;
}

/* Reads the Tunnel Create Request ([MS-RDPEMT] 2.2.2.1) and accepts it. */
static BOOL server_create_tunnel(TestCtx* ctx)
{
	if (!server_run_until_received(ctx, 28, 5000))
		return FALSE;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, Stream_Buffer(ctx->plain), 28);
	if ((Stream_Get_UINT8(s) != 0) || (Stream_Get_UINT16(s) != 24) || (Stream_Get_UINT8(s) != 4))
		return FALSE;
	if ((Stream_Get_UINT32(s) != REQUEST_ID) || (Stream_Get_UINT32(s) != 0))
		return FALSE;
	if (memcmp(Stream_ConstPointer(s), securityCookie, sizeof(securityCookie)) != 0)
		return FALSE;
	Stream_ResetPosition(ctx->plain);

	const BYTE response[8] = { 0x01, 0x04, 0x00, 0x04, 0, 0, 0, 0 };
	return SSL_write(ctx->ssl, response, sizeof(response)) == sizeof(response);
}

/* ---------------------------------------------------------------------------------------- */

static void ctx_free(TestCtx* ctx)
{
	rdpemt_free(ctx->emt);
	if (ctx->instance)
	{
		freerdp_context_free(ctx->instance);
		freerdp_free(ctx->instance);
	}
	if (ctx->ssl)
		SSL_free(ctx->ssl); /* frees both BIOs */
	SSL_CTX_free(ctx->sslCtx);
	if (ctx->socket != INVALID_SOCKET)
		closesocket(ctx->socket);
	Stream_Free(ctx->plain, TRUE);
	memset(ctx, 0, sizeof(*ctx));
	ctx->socket = INVALID_SOCKET;
}

/* A client that has yet to start, and the server it will find. */
static BOOL ctx_init(TestCtx* ctx, BOOL wrongKey)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->socket = INVALID_SOCKET;
	if (!server_open(ctx))
		return FALSE;
	ctx->instance = freerdp_new();
	if (!ctx->instance || !freerdp_context_new(ctx->instance))
		return FALSE;

	DWORD length = 0;
	BYTE* key = server_public_key(ctx, &length);
	if (!key || (length == 0))
		return FALSE;
	if (wrongKey)
		key[length / 2] ^= 0x01;
	ctx->emt = rdpemt_new(WLog_Get(TAG), REQUEST_ID, securityCookie, "localhost", key, length,
	                      on_event, ctx);
	free(key);
	if (!ctx->emt)
		return FALSE;
	rdpemt_set_context(ctx->emt, ctx->instance->context);
	return TRUE;
}

static BOOL ctx_start(TestCtx* ctx)
{
	return rdpemt_start(ctx->emt, (const struct sockaddr*)&ctx->address, sizeof(ctx->address));
}

static BOOL ctx_connect(TestCtx* ctx)
{
	return ctx_init(ctx, FALSE) && ctx_start(ctx) && server_create_tunnel(ctx) &&
	       server_run_until(ctx, &ctx->ready, 1, 5000);
}

/* ---------------------------------------------------------------------------------------- */

static BOOL tunnel_carries_data_both_ways(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));

	CHECK(!rdpemt_send_blocked(ctx.emt));
	CHECK(rdpemt_send_data(ctx.emt, (const BYTE*)"hello", 5));
	CHECK(server_run_until_received(&ctx, 9, 2000));
	const BYTE up[] = { TUNNEL_DATA, 5, 0, 4, 'h', 'e', 'l', 'l', 'o' };
	CHECK(memcmp(Stream_Buffer(ctx.plain), up, sizeof(up)) == 0);

	const BYTE down[] = { TUNNEL_DATA, 3, 0, 4, 'a', 'b', 'c' };
	CHECK(SSL_write(ctx.ssl, down, sizeof(down)) == sizeof(down));
	CHECK(server_run_until(&ctx, &ctx.dataLength, 3, 2000));
	CHECK(counter(&ctx.failed) == 0);
	CHECK(counter(&ctx.writable) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL other_certificate_is_rejected(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_init(&ctx, TRUE));
	CHECK(ctx_start(&ctx));
	CHECK(server_run_until(&ctx, &ctx.failed, 1, 5000));
	CHECK(counter(&ctx.ready) == 0);
	CHECK(Stream_GetPosition(ctx.plain) == 0); /* the cookie was not given away */
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The network takes nothing any more: the sender is told to hold back after a bounded amount of
 * data, and to go on once it takes some again. Nothing of it is lost. */
static BOOL sender_holds_back_while_nothing_gets_through(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	BYTE data[1000];
	memset(data, 'x', sizeof(data));

	ctx.silent = TRUE;
	size_t sent = 0;
	while (!rdpemt_send_blocked(ctx.emt))
	{
		CHECK(sent < 1000);
		CHECK(rdpemt_send_data(ctx.emt, data, sizeof(data)));
		sent++;
	}
	CHECK(sent > 10);
	CHECK(sent < 300);
	Sleep(50);
	CHECK(counter(&ctx.writable) == 0);
	CHECK(rdpemt_send_blocked(ctx.emt));

	ctx.silent = FALSE;
	CHECK(server_run_until(&ctx, &ctx.writable, 1, 5000));
	CHECK(!rdpemt_send_blocked(ctx.emt));
	CHECK(server_run_until_received(&ctx, sent * (sizeof(data) + 4), 10000));
	CHECK(counter(&ctx.failed) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The tunnel follows the TLS settings of the session. */
static BOOL tls_settings_apply_to_the_tunnel(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_init(&ctx, FALSE));
	rdpSettings* settings = ctx.instance->context->settings;
	CHECK(freerdp_settings_set_uint16(settings, FreeRDP_TLSMinVersion, TLS1_2_VERSION));
	CHECK(freerdp_settings_set_uint16(settings, FreeRDP_TLSMaxVersion, TLS1_2_VERSION));
	CHECK(freerdp_settings_set_string(settings, FreeRDP_AllowedTlsCiphers,
	                                  "ECDHE-RSA-AES256-SHA384"));
	CHECK(ctx_start(&ctx));
	CHECK(server_create_tunnel(&ctx));
	CHECK(server_run_until(&ctx, &ctx.ready, 1, 5000));
	CHECK(SSL_version(ctx.ssl) == TLS1_2_VERSION);
	CHECK(strcmp(SSL_get_cipher_name(ctx.ssl), "ECDHE-RSA-AES256-SHA384") == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A session limited to TLS below 1.2 gets no tunnel, rather than one that ignores the limit. */
static BOOL old_tls_only_gets_no_tunnel(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_init(&ctx, FALSE));
	rdpSettings* settings = ctx.instance->context->settings;
	CHECK(freerdp_settings_set_uint16(settings, FreeRDP_TLSMinVersion, TLS1_1_VERSION));
	CHECK(freerdp_settings_set_uint16(settings, FreeRDP_TLSMaxVersion, TLS1_1_VERSION));
	CHECK(ctx_start(&ctx));
	CHECK(server_run_until(&ctx, &ctx.failed, 1, 5000));
	CHECK(counter(&ctx.ready) == 0);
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
	{ "tunnel_carries_data_both_ways", tunnel_carries_data_both_ways },
	{ "other_certificate_is_rejected", other_certificate_is_rejected },
	{ "sender_holds_back_while_nothing_gets_through",
	  sender_holds_back_while_nothing_gets_through },
	{ "tls_settings_apply_to_the_tunnel", tls_settings_apply_to_the_tunnel },
	{ "old_tls_only_gets_no_tunnel", old_tls_only_gets_no_tunnel },
};

int TestRdpEmt(int argc, char* argv[])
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
