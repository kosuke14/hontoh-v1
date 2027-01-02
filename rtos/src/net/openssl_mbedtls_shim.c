/*
 * Hontoh RTOS - OpenSSL-API-compatible shim over vendored mbedTLS 3.6.8.
 *
 * See openssl_mbedtls_shim.h for the contract with sonix-player's tls.c.
 * This file is the TLS layer of the bare-metal image: no dlopen, no libssl,
 * no POSIX beyond the socket fd handed in through SSL_set_fd() (recv()/send()
 * on it, as forwarded by rtos/player/glue_net.c to the registered stack).
 *
 * Object model
 * ------------
 *   SSL_CTX   one shared context (tls.c builds exactly one, rebuilds it when
 *             settings change).  Owns the trust store, the SSL config, the
 *             entropy pool and the CTR-DRBG.  Reference-counted like OpenSSL:
 *             SSL_new() takes a reference, so tls.c's reload() can free the
 *             context while a connection it spawned is still running, and the
 *             last SSL_free() reaps it.
 *   SSL       one connection.  Wraps a mbedtls_ssl_context; owns the fd, the
 *             OpenSSL-style verify callback slot and the error bookkeeping
 *             SSL_get_error()/SSL_get_verify_result() read back.
 *
 * Verification model
 * ------------------
 * mbedTLS verifies the chain itself (against the context's CA list) and
 * reports per-certificate MBEDTLS_X509_BADCERT_* flags through ONE user
 * callback per certificate.  We install our own adapter as that callback:
 * it translates the flags to an OpenSSL X509_V_* error, exposes a shim
 * X509_STORE_CTX to the tls.c-provided preverify callback, and writes the
 * (possibly cleared) flags back.  Clearing is load-bearing: relaxed mode
 * clears the error inside the callback exactly the way tls.c does with real
 * OpenSSL, and mbedTLS accepts the chain only if no flags remain.
 *
 * Error reporting
 * ---------------
 * SSL_get_error() reconstructs OpenSSL's answer from the last mbedTLS status
 * plus the errno the fd callbacks recorded.  The one deliberate deviation is
 * documented in the header: on a blocking fd (the only kind the player uses;
 * http.c sets SO_RCVTIMEO/SO_SNDTIMEO), EAGAIN becomes SSL_ERROR_SYSCALL
 * rather than WANT_READ/WRITE, because tls.c's timeout messages are written
 * against that behaviour.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <mbedtls/ssl.h>
#include <mbedtls/net_sockets.h>	/* MBEDTLS_ERR_NET_* codes only */
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/error.h>
#include <mbedtls/version.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>

#include "openssl_mbedtls_shim.h"

/* ---- MBEDTLS_PLATFORM_ZEROIZE_ALT ------------------------------------------ *
 *
 * Upstream mbedtls_platform_zeroize() calls explicit_bzero() when compiled
 * against glibc >= 2.25 headers; the sysroot headers used for declarations
 * here are exactly that, but the freestanding image has no libc to answer
 * the call.  The portable fallback: memset through a volatile function
 * pointer (defeats dead-store elimination) plus a compiler memory barrier.
 */
void mbedtls_platform_zeroize(void *buf, size_t len)
{
	static void *(*const volatile memset_func)(void *, int, size_t) = memset;

	if (buf == NULL || len == 0)
		return;
	memset_func(buf, 0, len);
	__asm__ __volatile__("" : : "r"(buf) : "memory");
}

/* mbedTLS error codes used by the fd callbacks and the error mapping. */
#define SHIM_ERR_WANT_READ    MBEDTLS_ERR_SSL_WANT_READ
#define SHIM_ERR_WANT_WRITE   MBEDTLS_ERR_SSL_WANT_WRITE
#define SHIM_ERR_NET_RECV     MBEDTLS_ERR_NET_RECV_FAILED
#define SHIM_ERR_NET_SEND     MBEDTLS_ERR_NET_SEND_FAILED
#define SHIM_ERR_CONN_RESET   MBEDTLS_ERR_NET_CONN_RESET

/* Struct tags, so tls.c's identical typedefs are legal C11 redefinitions. */
struct ssl_method_st {
	uint32_t magic;
	const char *name;
};

struct ssl_ctx_st {
	uint32_t magic;

	/* mbedTLS state owned by the context. */
	mbedtls_ssl_config conf;
	mbedtls_x509_crt ca;
	mbedtls_entropy_context entropy;
	mbedtls_ctr_drbg_context drbg;

	/* Reference counting (OpenSSL's SSL_new() takes a reference on the
	 * context; tls.c relies on it in reload()). */
	pthread_mutex_t lock;
	int refs;
	int orphan;		/* SSL_CTX_free() ran; die with the last SSL */

	/* OpenSSL-side knobs. */
	int *c12;		/* TLS 1.2 ciphersuite list (OpenSSL names) */
	int n12;
	int *c13;		/* TLS 1.3 ciphersuite list (OpenSSL names) */
	int n13;
	int *ciphers;		/* merged 0-terminated list handed to mbedTLS */
	int nciphers;
	uint16_t *groups;	/* 0-terminated IANA group list, conf_groups() */
	int ngroups;
	int verify_mode;
	int (*ctx_verify_cb)(int, X509_STORE_CTX *);
};

struct ssl_st {
	uint32_t magic;

	mbedtls_ssl_context mssl;
	struct ssl_ctx_st *ctx;	/* context we hold a reference on */
	int fd;
	int nonblock;		/* fd known (or declared) nonblocking */
	int shutdown_done;

	/* errno of the last failed fd operation, for SSL_get_error(). */
	int last_errno;
	/* Last mbedTLS status of a handshake/read/write, for SSL_get_error(). */
	int last_mbedtls_err;
	/* Verification flags/error of the last failed handshake: mbedTLS can
	 * drop the failing certificate's flags when our adapter aborts the
	 * chain walk, and SSL_get_verify_result() still has to report them. */
	unsigned long last_verify_flags;
	long last_verify_error;

	/* Per-connection verify callback (tls.c installs relaxed_verify_cb in
	 * relaxed mode; mbedtls_ssl_set_verify() overrides conf-level). */
	int (*verify_cb)(int, X509_STORE_CTX *);
	int verify_mode;
};

#define SHIM_MAGIC_METHOD 0x48534C4Du /* "HSLM" */
#define SHIM_MAGIC_CTX    0x48534354u /* "HSCT" */
#define SHIM_MAGIC_SSL    0x4853534Cu /* "HSSL" */

/* The hostname doubles as SNI and as the certificate check target in
 * mbedTLS; cap it like OpenSSL's TLSEXT_max len. */
#define SHIM_HOSTNAME_MAX 256

/* ---- small helpers --------------------------------------------------------- */

static const char *SHIM_VERSION_TEXT =
	"mbedTLS " MBEDTLS_VERSION_STRING " (Hontoh OpenSSL-API shim)";

/* Debug output: silent unless HONTOH_TLS_DEBUG is set to 0..4. */
static void shim_dbg(void *ctx, int level, const char *file, int line,
		     const char *str)
{
	static int dbg_level = -1;
	const char *env;

	(void)ctx;
	if (dbg_level < 0) {
		dbg_level = 0;
		env = getenv("HONTOH_TLS_DEBUG");
		if (env && env[0] >= '0' && env[0] <= '4')
			dbg_level = env[0] - '0';
	}
	if (dbg_level >= level)
		fprintf(stderr, "mbedtls:%s:%04d: %s", file, line, str);
}

/* ---- ERR queue (OpenSSL-style, one small global ring) ---------------------- */

#define SHIM_ERR_QUEUE 8

static unsigned long g_err_queue[SHIM_ERR_QUEUE];
static int g_err_head;		/* next slot to fill */
static int g_err_count;
static pthread_mutex_t g_err_lock = PTHREAD_MUTEX_INITIALIZER;

static void err_push(int mbedtls_code)
{
	pthread_mutex_lock(&g_err_lock);
	g_err_queue[g_err_head] = (unsigned long)(uint32_t)mbedtls_code;
	g_err_head = (g_err_head + 1) % SHIM_ERR_QUEUE;
	if (g_err_count < SHIM_ERR_QUEUE)
		g_err_count++;
	pthread_mutex_unlock(&g_err_lock);
}

unsigned long hontoh_shim_ERR_get_error(void)
{
	unsigned long code = 0;
	int tail;

	pthread_mutex_lock(&g_err_lock);
	if (g_err_count > 0) {
		tail = (g_err_head - g_err_count + SHIM_ERR_QUEUE) %
		       SHIM_ERR_QUEUE;
		code = g_err_queue[tail];
		g_err_count--;
	}
	pthread_mutex_unlock(&g_err_lock);
	return code;
}

void hontoh_shim_ERR_error_string_n(unsigned long e, char *buf, size_t len)
{
	char text[128];
	int code = (int)(uint32_t)e;

	if (!buf || len == 0)
		return;
	buf[0] = '\0';
	if (e == 0) {
		snprintf(buf, len, "(no error)");
		return;
	}
	text[0] = '\0';
	mbedtls_strerror(code, text, sizeof(text));
	snprintf(buf, len, "mbedtls error %d: %s", code, text);
}

/* ---- mbedTLS verification flags <-> OpenSSL X509_V_* ------------------------ */

/* The trust ones are what relaxed mode forgives (see tls.c); the priority
 * order below picks the most specific, most actionable error first so the
 * localized message names the actual problem. */
static long shim_flags_to_x509(uint32_t flags)
{
	if (flags == 0)
		return X509_V_OK;
	if (flags & MBEDTLS_X509_BADCERT_EXPIRED)
		return X509_V_ERR_CERT_HAS_EXPIRED;
	if (flags & MBEDTLS_X509_BADCERT_FUTURE)
		return X509_V_ERR_CERT_NOT_YET_VALID;
	if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH)
		return X509_V_ERR_HOSTNAME_MISMATCH;
	if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
		return X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY;
	if (flags & MBEDTLS_X509_BADCERT_MISSING)
		return X509_V_ERR_CERT_REJECTED;
	if (flags & MBEDTLS_X509_BADCERT_REVOKED)
		return X509_V_ERR_CERT_REVOKED;
	if (flags & (MBEDTLS_X509_BADCERT_KEY_USAGE |
		     MBEDTLS_X509_BADCERT_EXT_KEY_USAGE |
		     MBEDTLS_X509_BADCERT_NS_CERT_TYPE))
		return X509_V_ERR_INVALID_PURPOSE;
	if (flags & (MBEDTLS_X509_BADCERT_BAD_MD |
		     MBEDTLS_X509_BADCERT_BAD_PK |
		     MBEDTLS_X509_BADCERT_BAD_KEY))
		return X509_V_ERR_CERT_REJECTED;
	if (flags & MBEDTLS_X509_BADCERT_OTHER)
		return X509_V_ERR_APPLICATION_VERIFICATION;
	return X509_V_ERR_APPLICATION_VERIFICATION;
}

const char *hontoh_shim_X509_verify_cert_error_string(long n)
{
	switch (n) {
	case X509_V_OK:					return "ok";
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
		return "unable to get local issuer certificate";
	case X509_V_ERR_CERT_SIGNATURE_FAILURE:
		return "certificate signature failure";
	case X509_V_ERR_CERT_NOT_YET_VALID:		return "certificate is not yet valid";
	case X509_V_ERR_CERT_HAS_EXPIRED:		return "certificate has expired";
	case X509_V_ERR_CRL_NOT_YET_VALID:		return "CRL is not yet valid";
	case X509_V_ERR_CRL_HAS_EXPIRED:		return "CRL has expired";
	case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
		return "self-signed certificate";
	case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
		return "self-signed certificate in certificate chain";
	case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
		return "unable to verify the first certificate";
	case X509_V_ERR_CERT_CHAIN_TOO_LONG:		return "certificate chain too long";
	case X509_V_ERR_CERT_REVOKED:			return "certificate revoked";
	case X509_V_ERR_INVALID_CA:			return "invalid CA certificate";
	case X509_V_ERR_PATH_LENGTH_EXCEEDED:
		return "path length constraint exceeded";
	case X509_V_ERR_INVALID_PURPOSE:		return "unsupported certificate purpose";
	case X509_V_ERR_CERT_UNTRUSTED:			return "certificate not trusted";
	case X509_V_ERR_CERT_REJECTED:			return "certificate rejected";
	case X509_V_ERR_UNHANDLED_CRITICAL_EXTENSION:
		return "unhandled critical extension";
	case X509_V_ERR_KEYUSAGE_NO_CERTSIGN:
		return "key usage does not include certificate signing";
	case X509_V_ERR_APPLICATION_VERIFICATION:
		return "application verification failure";
	case X509_V_ERR_HOSTNAME_MISMATCH:
		return "hostname mismatch";
	case X509_V_ERR_IP_ADDRESS_MISMATCH:
		return "IP address mismatch";
	default:					return "unknown certificate verification error";
	}
}

/* ---- shim X509_STORE_CTX (the object the preverify callback sees) ---------- */

struct x509_store_ctx_st {
	uint32_t magic;
	const mbedtls_x509_crt *crt;	/* certificate under inspection */
	int depth;
	uint32_t flags;			/* working copy, written back on return */
	long error;			/* current X509_V_* for get/set_error */
};

#define SHIM_MAGIC_STORE_CTX 0x48535843u /* "HSXC" */

long hontoh_shim_X509_STORE_CTX_get_error(X509_STORE_CTX *ctx)
{
	if (!ctx || ctx->magic != SHIM_MAGIC_STORE_CTX)
		return X509_V_ERR_APPLICATION_VERIFICATION;
	return ctx->error;
}

void hontoh_shim_X509_STORE_CTX_set_error(X509_STORE_CTX *ctx, int err)
{
	if (!ctx || ctx->magic != SHIM_MAGIC_STORE_CTX)
		return;
	ctx->error = err;
	/* OpenSSL semantics: setting X509_V_OK inside the callback forgives
	 * the certificate; every other error value just renames the failure.
	 * Clear the flags so mbedTLS agrees with what the callback decided. */
	if (err == X509_V_OK)
		ctx->flags = 0;
}

/* Trust anchoring while the store is empty: mbedtls_ssl_conf_ca_cb()'s
 * callback must hand over a heap-allocated chain that mbedTLS frees after
 * the verification, so this returns a fresh EMPTY chain.  An empty store
 * then still runs the verification (NOT_TRUSTED flags, the per-certificate
 * callback, hostname checks) instead of failing early with
 * MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED -- which is what lets tls.c's relaxed
 * mode reach a self-signed server when no CA bundle was found at all. */
static int shim_ca_cb(void *p, const mbedtls_x509_crt *child,
		      mbedtls_x509_crt **candidate_cas)
{
	mbedtls_x509_crt *empty;

	(void)p;
	(void)child;
	empty = calloc(1, sizeof(*empty));
	if (!empty)
		return MBEDTLS_ERR_X509_ALLOC_FAILED;
	mbedtls_x509_crt_init(empty);
	*candidate_cas = empty;
	return 0;
}

/* Once a non-empty store has been parsed, verification switches to the
 * plain ca_chain path (zero copy per handshake).  mbedtls_ssl_conf_ca_cb()
 * must NOT be called with NULL here: it would also clear ca_chain (the two
 * setters are mutually exclusive by design), leaving no anchor at all.
 * conf_ca_chain() alone clears the callback. */
static void ctx_update_anchoring(struct ssl_ctx_st *c)
{
	if (c->ca.raw.len != 0)
		mbedtls_ssl_conf_ca_chain(&c->conf, &c->ca, NULL);
	/* Empty store: keep the ca_cb armed (see shim_ca_cb). */
}

static int shim_verify_adapter(void *p, mbedtls_x509_crt *crt, int depth,
			       uint32_t *flags)
{
	struct ssl_st *ssl = NULL;
	struct ssl_ctx_st *ctx = NULL;
	int (*user_cb)(int, X509_STORE_CTX *) = NULL;
	struct x509_store_ctx_st sctx;
	long err = shim_flags_to_x509(*flags);
	int rc = 1;	/* OpenSSL-style "continue" when no callback is set */

	if (p && ((struct ssl_st *)p)->magic == SHIM_MAGIC_SSL) {
		ssl = (struct ssl_st *)p;
		user_cb = ssl->verify_cb;
	} else if (p && ((struct ssl_ctx_st *)p)->magic == SHIM_MAGIC_CTX) {
		ctx = (struct ssl_ctx_st *)p;
		user_cb = ctx->ctx_verify_cb;
	}

	if (user_cb) {
		sctx.magic = SHIM_MAGIC_STORE_CTX;
		sctx.crt = crt;
		sctx.depth = depth;
		sctx.flags = *flags;
		sctx.error = err;

		rc = user_cb(err == X509_V_OK, &sctx);
		*flags = sctx.flags;
		err = shim_flags_to_x509(*flags);
	} else if (*flags != 0) {
		/* Strict mode: no callback, flags stay, mbedTLS rejects via
		 * the authmode; just record the cause for diagnostics. */
		;
	}

	if (ssl && *flags != 0) {
		ssl->last_verify_flags |= *flags;
		ssl->last_verify_error = err;
	}

	/* mbedTLS convention: 0 = continue (remaining flags fail through the
	 * authmode), non-zero = abort the walk with this error.  A rejected
	 * callback returns the same code a plain verification failure would,
	 * so SSL_get_verify_result() and the handshake error stay consistent. */
	if (rc == 0)
		return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
	return 0;
}

/* ---- fd BIO ---------------------------------------------------------------- */

static int shim_send_cb(void *p, const unsigned char *buf, size_t len)
{
	struct ssl_st *s = (struct ssl_st *)p;
	ssize_t n;

	n = send(s->fd, buf, len, 0);
	if (n >= 0)
		return (int)n;
	s->last_errno = errno;
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return SHIM_ERR_WANT_WRITE;
	if (errno == EPIPE || errno == ECONNRESET)
		return SHIM_ERR_CONN_RESET;
	return SHIM_ERR_NET_SEND;
}

static int shim_recv_cb(void *p, unsigned char *buf, size_t len)
{
	struct ssl_st *s = (struct ssl_st *)p;
	ssize_t n;

	n = recv(s->fd, buf, len, 0);
	if (n > 0)
		return (int)n;
	if (n == 0)
		return 0;	/* peer EOF; ssl layer -> CONN_EOF */
	s->last_errno = errno;
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return SHIM_ERR_WANT_READ;
	if (errno == EPIPE || errno == ECONNRESET)
		return SHIM_ERR_CONN_RESET;
	return SHIM_ERR_NET_RECV;
}

/* ---- init ------------------------------------------------------------------ */

int hontoh_shim_init(void)
{
	static int done;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	psa_status_t status;

	pthread_mutex_lock(&lock);
	if (done) {
		pthread_mutex_unlock(&lock);
		return 0;
	}

	/* PSA key slots (TLS 1.3 key schedule).  Seeds its own CTR-DRBG from
	 * the entropy pool, i.e. from mbedtls_hardware_poll() in
	 * hontoh_entropy.c. */
	status = psa_crypto_init();
	if (status != PSA_SUCCESS) {
		fprintf(stderr, "tls: psa_crypto_init failed (%ld)\n",
			(long)status);
		pthread_mutex_unlock(&lock);
		return -1;
	}

	/* Nothing else to arm: the per-context entropy/DRBG pair is seeded in
	 * SSL_CTX_new.  mbedtls_platform_set_time etc. are not needed -- the
	 * glue provides time()/gmtime_r() directly. */
	done = 1;
	pthread_mutex_unlock(&lock);
	return 0;
}

/* ---- context ---------------------------------------------------------------- */

const SSL_METHOD *hontoh_shim_TLS_client_method(void)
{
	static const struct ssl_method_st client_method = {
		SHIM_MAGIC_METHOD, "mbedTLS TLS client"
	};
	return (SSL_METHOD *)&client_method;
}

/* OpenSSL ciphersuite names (what TLS_SHAPE_CIPHERS holds) -> mbedTLS IDs.
 * Unknown names are skipped with a log line: the config knob is an
 * experiment harness, and a half-matched list is still a valid list. */
struct cipher_name {
	const char *name;
	int id;
};

static const struct cipher_name shim_cipher_names[] = {
	/* TLS 1.3 */
	{ "TLS_AES_128_GCM_SHA256",		MBEDTLS_TLS1_3_AES_128_GCM_SHA256 },
	{ "TLS_AES_256_GCM_SHA384",		MBEDTLS_TLS1_3_AES_256_GCM_SHA384 },
	{ "TLS_CHACHA20_POLY1305_SHA256",	MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256 },
	{ "TLS_AES_128_CCM_SHA256",		MBEDTLS_TLS1_3_AES_128_CCM_SHA256 },
	{ "TLS_AES_128_CCM_8_SHA256",		MBEDTLS_TLS1_3_AES_128_CCM_8_SHA256 },
	/* TLS 1.2, ECDHE */
	{ "ECDHE-RSA-AES128-GCM-SHA256",	MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 },
	{ "ECDHE-RSA-AES256-GCM-SHA384",	MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384 },
	{ "ECDHE-ECDSA-AES128-GCM-SHA256",	MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256 },
	{ "ECDHE-ECDSA-AES256-GCM-SHA384",	MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384 },
	{ "ECDHE-RSA-CHACHA20-POLY1305",	MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256 },
	{ "ECDHE-ECDSA-CHACHA20-POLY1305",	MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256 },
	{ "ECDHE-RSA-AES128-SHA256",		MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256 },
	{ "ECDHE-RSA-AES256-SHA384",		MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384 },
	{ "ECDHE-ECDSA-AES128-SHA256",		MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256 },
	{ "ECDHE-ECDSA-AES256-SHA384",		MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA384 },
	{ "ECDHE-RSA-AES128-SHA",		MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA },
	{ "ECDHE-RSA-AES256-SHA",		MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA },
	{ "ECDHE-ECDSA-AES128-SHA",		MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA },
	{ "ECDHE-ECDSA-AES256-SHA",		MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA },
	/* TLS 1.2, plain RSA key exchange */
	{ "AES128-GCM-SHA256",			MBEDTLS_TLS_RSA_WITH_AES_128_GCM_SHA256 },
	{ "AES256-GCM-SHA384",			MBEDTLS_TLS_RSA_WITH_AES_256_GCM_SHA384 },
	{ "AES128-SHA256",			MBEDTLS_TLS_RSA_WITH_AES_128_CBC_SHA256 },
	{ "AES128-SHA",				MBEDTLS_TLS_RSA_WITH_AES_128_CBC_SHA },
	{ "AES256-SHA",				MBEDTLS_TLS_RSA_WITH_AES_256_CBC_SHA },
	{ NULL, 0 }
};

/* OpenSSL group names -> IANA group IDs for mbedtls_ssl_conf_groups(). */
struct group_name {
	const char *name;
	uint16_t id;
};

static const struct group_name shim_group_names[] = {
	{ "X25519",		MBEDTLS_SSL_IANA_TLS_GROUP_X25519 },
	{ "x25519",		MBEDTLS_SSL_IANA_TLS_GROUP_X25519 },
	{ "P-256",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1 },
	{ "prime256v1",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1 },
	{ "secp256r1",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1 },
	{ "P-384",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1 },
	{ "secp384r1",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1 },
	{ "P-521",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP521R1 },
	{ "secp521r1",		MBEDTLS_SSL_IANA_TLS_GROUP_SECP521R1 },
	{ NULL, 0 }
};

/* mbedTLS takes ONE ciphersuite list (0-terminated) and filters it by
 * protocol version itself, while OpenSSL keeps separate TLS 1.2 / 1.3
 * lists.  Store the two OpenSSL lists and rebuild the merged array on
 * every change; a NULL/empty list restores the library default order. */
static void ctx_rebuild_ciphers(struct ssl_ctx_st *c)
{
	int total = c->n12 + c->n13;
	int *grown;
	int i, o = 0;

	if (total == 0) {
		free(c->ciphers);
		c->ciphers = NULL;
		c->nciphers = 0;
		mbedtls_ssl_conf_ciphersuites(&c->conf, NULL);
		return;
	}
	grown = realloc(c->ciphers, ((size_t)total + 1) * sizeof(int));
	if (!grown)
		return;			/* keep the previous list */
	c->ciphers = grown;
	for (i = 0; i < c->n12; i++)
		c->ciphers[o++] = c->c12[i];
	for (i = 0; i < c->n13; i++)
		c->ciphers[o++] = c->c13[i];
	c->ciphers[o] = 0;
	c->nciphers = total;
	mbedtls_ssl_conf_ciphersuites(&c->conf, c->ciphers);
}

/* Parses a colon-separated OpenSSL name list into `out` (at most `max`
 * entries).  Unknown names are logged and skipped, never fatal.  Returns
 * the number of mapped entries. */
static int parse_cipher_names(const char *str, int *out, int max)
{
	const char *p = str;
	int n = 0, any = 0, known = 0;

	if (!str || !str[0])
		return 0;

	while (*p) {
		char name[64];
		size_t len = 0;
		const struct cipher_name *cn;

		while (*p == ':' || *p == ' ' || *p == '\t')
			p++;
		while (p[len] && p[len] != ':' && p[len] != ' ' &&
		       p[len] != '\t' && len < sizeof(name) - 1)
			len++;
		if (len == 0)
			break;
		memcpy(name, p, len);
		name[len] = '\0';
		p += len;
		any++;

		for (cn = shim_cipher_names; cn->name; cn++) {
			if (strcmp(cn->name, name) == 0)
				break;
		}
		if (!cn->name) {
			fprintf(stderr,
				"tls: cipher %s not supported by mbedTLS, ignored\n",
				name);
			continue;
		}
		if (n < max)
			out[n++] = cn->id;
		known++;
	}
	fprintf(stderr, "tls: cipher list: %d of %d names mapped\n", known,
		any);
	return n;
}

static int ctx_parse_cipher_list(struct ssl_ctx_st *c, const char *str)
{
	int matched[64];
	int n = parse_cipher_names(str, matched, (int)(sizeof(matched) /
						      sizeof(matched[0])));
	int *fresh = NULL;

	if (n > 0) {
		fresh = malloc((size_t)n * sizeof(int));
		if (!fresh)
			return 0;
		memcpy(fresh, matched, (size_t)n * sizeof(int));
	}
	free(c->c12);
	c->c12 = fresh;
	c->n12 = n;
	ctx_rebuild_ciphers(c);
	/* OpenSSL returns 0 when nothing could be enabled. */
	return n > 0 ? 1 : 0;
}

static int ctx_parse_ciphersuites(struct ssl_ctx_st *c, const char *str)
{
	int matched[64];
	int n = parse_cipher_names(str, matched, (int)(sizeof(matched) /
						      sizeof(matched[0])));
	int *fresh = NULL;

	if (n > 0) {
		fresh = malloc((size_t)n * sizeof(int));
		if (!fresh)
			return 0;
		memcpy(fresh, matched, (size_t)n * sizeof(int));
	}
	free(c->c13);
	c->c13 = fresh;
	c->n13 = n;
	ctx_rebuild_ciphers(c);
	return n > 0 ? 1 : 0;
}

static void ctx_apply_groups(struct ssl_ctx_st *c, uint16_t *list, int n)
{
	if (n > 0) {
		/* mbedtls_ssl_conf_groups() wants a 0-terminated list and
		 * keeps the pointer. */
		uint16_t *grown =
			realloc(c->groups, ((size_t)n + 1) * sizeof(uint16_t));

		if (grown) {
			c->groups = grown;
			memcpy(c->groups, list, (size_t)n * sizeof(uint16_t));
			c->groups[n] = 0;
			c->ngroups = n;
			mbedtls_ssl_conf_groups(&c->conf, c->groups);
		}
	}
}

static long ctx_groups_list(struct ssl_ctx_st *c, const char *str)
{
	uint16_t matched[16];
	int n = 0;
	const char *p = str;

	if (!str || !str[0])
		return 0;
	while (*p) {
		char name[32];
		size_t len = 0;
		const struct group_name *gn;

		while (*p == ':' || *p == ' ' || *p == '\t')
			p++;
		while (p[len] && p[len] != ':' && p[len] != ' ' &&
		       p[len] != '\t' && len < sizeof(name) - 1)
			len++;
		if (len == 0)
			break;
		memcpy(name, p, len);
		name[len] = '\0';
		p += len;

		for (gn = shim_group_names; gn->name; gn++) {
			if (strcmp(gn->name, name) == 0)
				break;
		}
		if (!gn->name) {
			fprintf(stderr,
				"tls: group %s not supported by mbedTLS, ignored\n",
				name);
			continue;
		}
		if (n < (int)(sizeof(matched) / sizeof(matched[0])))
			matched[n++] = gn->id;
	}
	ctx_apply_groups(c, matched, n);
	return n > 0 ? 1 : 0;
}

/* OpenSSL wire versions (0x0303 / 0x0304) are mbedTLS's internal enum values
 * (MBEDTLS_SSL_VERSION_TLS1_2/1_3), so the ctrl payload maps 1:1. */
static void ctx_set_min_version(struct ssl_ctx_st *c, long version)
{
	if (version == 0x0303)
		mbedtls_ssl_conf_min_tls_version(
			&c->conf, MBEDTLS_SSL_VERSION_TLS1_2);
	else if (version == 0x0304)
		mbedtls_ssl_conf_min_tls_version(
			&c->conf, MBEDTLS_SSL_VERSION_TLS1_3);
}

static void ctx_set_max_version(struct ssl_ctx_st *c, long version)
{
	if (version == 0x0303)
		mbedtls_ssl_conf_max_tls_version(
			&c->conf, MBEDTLS_SSL_VERSION_TLS1_2);
	else if (version == 0x0304)
		mbedtls_ssl_conf_max_tls_version(
			&c->conf, MBEDTLS_SSL_VERSION_TLS1_3);
}

long hontoh_shim_SSL_CTX_ctrl(SSL_CTX *ctx, int cmd, long larg, void *parg)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return 0;
	switch (cmd) {
	case SSL_CTRL_SET_MIN_PROTO_VERSION:
		ctx_set_min_version(c, larg);
		return 1;
	case SSL_CTRL_SET_MAX_PROTO_VERSION:
		ctx_set_max_version(c, larg);
		return 1;
	case SSL_CTRL_SET_GROUPS_LIST:
		return ctx_groups_list(c, (const char *)parg);
	default:
		fprintf(stderr, "tls: SSL_CTX_ctrl cmd %d not supported\n", cmd);
		return 0;
	}
}

long hontoh_shim_SSL_ctrl(SSL *ssl, int cmd, long larg, void *parg)
{
	struct ssl_st *s = (struct ssl_st *)ssl;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return 0;
	switch (cmd) {
	case SSL_CTRL_SET_TLSEXT_HOSTNAME:
		if (larg != TLSEXT_NAMETYPE_host_name)
			return 0;
		return hontoh_shim_SSL_set1_host(ssl, (const char *)parg);
	default:
		fprintf(stderr, "tls: SSL_ctrl cmd %d not supported\n", cmd);
		return 0;
	}
}

static void ctx_destroy(struct ssl_ctx_st *c);

SSL_CTX *hontoh_shim_SSL_CTX_new(const SSL_METHOD *method)
{
	struct ssl_ctx_st *c;
	int ret;

	if (!method || method->magic != SHIM_MAGIC_METHOD)
		return NULL;

	if (hontoh_shim_init() != 0)
		return NULL;

	c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->magic = SHIM_MAGIC_CTX;
	pthread_mutex_init(&c->lock, NULL);
	c->refs = 1;

	mbedtls_ssl_config_init(&c->conf);
	mbedtls_x509_crt_init(&c->ca);
	mbedtls_entropy_init(&c->entropy);
	mbedtls_ctr_drbg_init(&c->drbg);

	ret = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
					  MBEDTLS_SSL_TRANSPORT_STREAM,
					  MBEDTLS_SSL_PRESET_DEFAULT);
	if (ret != 0) {
		fprintf(stderr, "tls: ssl_config_defaults failed -0x%04X\n",
			(unsigned)-ret);
		ctx_destroy(c);
		return NULL;
	}

	/* Deterministic seed personalisation: distinguishes this use of the
	 * DRBG from every other consumer of the same entropy pool. */
	ret = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func,
				    &c->entropy,
				    (const unsigned char *)"hontoh-tls", 10);
	if (ret != 0) {
		fprintf(stderr, "tls: ctr_drbg_seed failed -0x%04X\n",
			(unsigned)-ret);
		ctx_destroy(c);
		return NULL;
	}

	mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
	mbedtls_ssl_conf_dbg(&c->conf, shim_dbg, NULL);
	mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_verify(&c->conf, shim_verify_adapter, c);
	/* Trust anchoring starts through the CA callback (empty store, see
	 * shim_ca_cb); ctx_update_anchoring() switches to the plain ca_chain
	 * path once a bundle has been parsed in. */
	mbedtls_ssl_conf_ca_cb(&c->conf, shim_ca_cb, c);

	/* Player default (matches tls.c's ctrl call, kept as a floor even if
	 * the caller never sets versions): no TLS 1.1 or older. */
	mbedtls_ssl_conf_min_tls_version(&c->conf, MBEDTLS_SSL_VERSION_TLS1_2);
	mbedtls_ssl_conf_max_tls_version(&c->conf, MBEDTLS_SSL_VERSION_TLS1_3);

	return (SSL_CTX *)c;
}

/* Frees the context contents.  Called with refs == 0 only. */
static void ctx_destroy(struct ssl_ctx_st *c)
{
	mbedtls_ctr_drbg_free(&c->drbg);
	mbedtls_entropy_free(&c->entropy);
	mbedtls_x509_crt_free(&c->ca);
	mbedtls_ssl_config_free(&c->conf);
	free(c->c12);
	free(c->c13);
	free(c->ciphers);
	free(c->groups);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

void hontoh_shim_SSL_CTX_free(SSL_CTX *ctx)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;
	int die;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return;
	pthread_mutex_lock(&c->lock);
	c->orphan = 1;
	c->refs--;
	die = (c->refs <= 0);
	pthread_mutex_unlock(&c->lock);
	if (die)
		ctx_destroy(c);
}

void hontoh_shim_SSL_CTX_set_verify(SSL_CTX *ctx, int mode, void *callback)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return;
	c->verify_mode = mode;
	/* tls.c passes NULL here; the slot accepts an OpenSSL-style callback
	 * for symmetry with SSL_set_verify(). */
	c->ctx_verify_cb = (int (*)(int, X509_STORE_CTX *))callback;
}

int hontoh_shim_SSL_CTX_set_cipher_list(void *ctx, const char *str)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return 0;
	return ctx_parse_cipher_list(c, str);
}

int hontoh_shim_SSL_CTX_set_ciphersuites(void *ctx, const char *str)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return 0;
	return ctx_parse_ciphersuites(c, str);
}

/* ---- file loading ------------------------------------------------------------ */

/* Reads a whole file through the player's stdio glue (VFS-backed).  Returns
 * a NUL-terminated heap buffer and its length (excluding the terminator). */
static unsigned char *shim_read_file(const char *path, size_t *out_len)
{
	FILE *f;
	unsigned char *buf;
	long size;

	if (!path || !path[0])
		return NULL;
	f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
	    size > (1L << 22)) {	/* 4 MiB cap: no bundle is bigger */
		fclose(f);
		return NULL;
	}
	rewind(f);
	buf = malloc((size_t)size + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	buf[size] = '\0';
	*out_len = (size_t)size;
	return buf;
}

/* Parses a NUL-terminated PEM buffer into the trust store.  mbedtls_x509_crt_parse()
 * requires the terminator to sit WITHIN buflen for PEM input (its scan looks
 * for it), so the length handed over includes it. */
static int ctx_parse_pem(struct ssl_ctx_st *c, const unsigned char *pem,
			 size_t len)
{
	int ret;

	ret = mbedtls_x509_crt_parse(&c->ca, pem, len + 1);
	if (ret < 0) {
		fprintf(stderr, "tls: x509 parse failed -0x%04X\n",
			(unsigned)-ret);
		return 0;
	}
	if (ret > 0)
		fprintf(stderr,
			"tls: %d certificate(s) in the bundle could not be parsed\n",
			ret);
	ctx_update_anchoring(c);
	return 1;
}

int hontoh_shim_SSL_CTX_load_verify_locations(SSL_CTX *ctx, const char *file,
					      const char *path)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return 0;

	if (file && file[0]) {
		size_t len = 0;
		unsigned char *buf = shim_read_file(file, &len);
		int ok;

		if (!buf) {
			fprintf(stderr, "tls: cannot read CA file %s\n", file);
			return 0;
		}
		ok = ctx_parse_pem(c, buf, len);
		free(buf);
		return ok;
	}

	if (path && path[0]) {
		/* Directory form: /etc/ssl/certs style.  The VFS supports
		 * opendir/readdir; every readable .pem/.crt/.cer file in it
		 * is parsed into the store. */
		DIR *dir = opendir(path);
		struct dirent *ent;
		int loaded = 0;

		if (!dir)
			return 0;
		while ((ent = readdir(dir)) != NULL) {
			char full[512];
			size_t len = 0;
			unsigned char *buf;
			const char *name = ent->d_name;

			if (name[0] == '.')
				continue;
			if (!strstr(name, ".pem") && !strstr(name, ".crt") &&
			    !strstr(name, ".cer"))
				continue;
			snprintf(full, sizeof(full), "%s/%s", path, name);
			buf = shim_read_file(full, &len);
			if (buf) {
				if (ctx_parse_pem(c, buf, len))
					loaded++;
				free(buf);
			}
		}
		closedir(dir);
		return loaded > 0 ? 1 : 0;
	}

	return 0;
}

/* Bare-metal truth: there are no compile-time default trust paths in an
 * image without a rootfs.  tls.c loads the embedded bundle explicitly, so
 * this staying at 0 is what keeps the CA log line honest. */
int hontoh_shim_SSL_CTX_set_default_verify_paths(SSL_CTX *ctx)
{
	(void)ctx;
	return 0;
}

int hontoh_shim_SSL_CTX_load_embedded_ca(SSL_CTX *ctx)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;
	size_t len = 0;
	const unsigned char *pem;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return 0;
	pem = hontoh_ca_bundle(&len);
	if (!pem || len == 0)
		return 0;
	return ctx_parse_pem(c, pem, len);
}

/* ---- connection -------------------------------------------------------------- */

SSL *hontoh_shim_SSL_new(SSL_CTX *ctx)
{
	struct ssl_ctx_st *c = (struct ssl_ctx_st *)ctx;
	struct ssl_st *s;
	int orphaned;

	if (!c || c->magic != SHIM_MAGIC_CTX)
		return NULL;

	pthread_mutex_lock(&c->lock);
	c->refs++;
	orphaned = c->orphan;
	pthread_mutex_unlock(&c->lock);
	if (orphaned) {
		/* Context freed while nobody held it: do not resurrect. */
		pthread_mutex_lock(&c->lock);
		c->refs--;
		pthread_mutex_unlock(&c->lock);
		return NULL;
	}

	s = calloc(1, sizeof(*s));
	if (!s) {
		pthread_mutex_lock(&c->lock);
		c->refs--;
		pthread_mutex_unlock(&c->lock);
		return NULL;
	}
	s->magic = SHIM_MAGIC_SSL;
	s->ctx = c;
	s->fd = -1;

	mbedtls_ssl_init(&s->mssl);
	if (mbedtls_ssl_setup(&s->mssl, &c->conf) != 0) {
		mbedtls_ssl_free(&s->mssl);
		free(s);
		pthread_mutex_lock(&c->lock);
		c->refs--;
		pthread_mutex_unlock(&c->lock);
		return NULL;
	}
	return (SSL *)s;
}

void hontoh_shim_SSL_free(SSL *ssl)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	struct ssl_ctx_st *c;
	int die;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return;
	c = s->ctx;
	mbedtls_ssl_free(&s->mssl);
	free(s);

	if (!c)
		return;
	pthread_mutex_lock(&c->lock);
	c->refs--;
	die = (c->refs <= 0);
	pthread_mutex_unlock(&c->lock);
	if (die)
		ctx_destroy(c);
}

void hontoh_shim_SSL_set_verify(SSL *ssl, int mode,
				int (*callback)(int ok, X509_STORE_CTX *ctx))
{
	struct ssl_st *s = (struct ssl_st *)ssl;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return;
	s->verify_mode = mode;
	s->verify_cb = callback;
	/* Per-connection override; takes precedence over the conf-level
	 * adapter exactly like mbedtls_ssl_set_verify() promises. */
	mbedtls_ssl_set_verify(&s->mssl, shim_verify_adapter, s);
}

int hontoh_shim_SSL_set_fd(SSL *ssl, int fd)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int flags;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return 0;
	s->fd = fd;
	s->nonblock = 0;
	flags = fcntl(fd, F_GETFL);
	if (flags >= 0 && (flags & O_NONBLOCK))
		s->nonblock = 1;
	mbedtls_ssl_set_bio(&s->mssl, s, shim_send_cb, shim_recv_cb, NULL);
	return 1;
}

int hontoh_shim_ssl_set_nonblock(SSL *ssl, int nonblock)
{
	struct ssl_st *s = (struct ssl_st *)ssl;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return 0;
	s->nonblock = nonblock ? 1 : 0;
	return 1;
}

/* SNI and hostname verification are one mechanism in mbedTLS:
 * mbedtls_ssl_set_hostname() sends the extension AND checks the name inside
 * the certificate during chain verification.  Calling it from both SSL_ctrl
 * (SNI slot) and SSL_set1_host (verification slot) is harmless: same string,
 * same result. */
int hontoh_shim_SSL_set1_host(SSL *ssl, const char *hostname)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int ret;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return 0;
	if (!hostname || !hostname[0])
		return 0;
	ret = mbedtls_ssl_set_hostname(&s->mssl, hostname);
	return ret == 0 ? 1 : 0;
}

int hontoh_shim_SSL_connect(SSL *ssl)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int ret;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return -1;
	s->last_errno = 0;
	s->last_mbedtls_err = 0;
	s->last_verify_flags = 0;
	s->last_verify_error = X509_V_OK;

	while ((ret = mbedtls_ssl_handshake(&s->mssl)) != 0) {
		if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
		    ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
			s->last_mbedtls_err = ret;
			return -1;	/* caller asks SSL_get_error() */
		}
		if (ret == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS)
			continue;
		s->last_mbedtls_err = ret;
		err_push(ret);
		return -1;
	}
	return 1;
}

int hontoh_shim_SSL_read(SSL *ssl, void *buf, int num)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int ret;

	if (!s || s->magic != SHIM_MAGIC_SSL || !buf || num <= 0)
		return -1;
	ret = mbedtls_ssl_read(&s->mssl, buf, (size_t)num);
	if (ret > 0)
		return ret;
	s->last_mbedtls_err = ret;
	if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ||
	    ret == MBEDTLS_ERR_SSL_CONN_EOF)
		return 0;	/* clean EOF: SSL_get_error -> ZERO_RETURN */
	if (ret != MBEDTLS_ERR_SSL_WANT_READ &&
	    ret != MBEDTLS_ERR_SSL_WANT_WRITE)
		err_push(ret);
	return -1;
}

int hontoh_shim_SSL_write(SSL *ssl, const void *buf, int num)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int ret;

	if (!s || s->magic != SHIM_MAGIC_SSL || !buf || num <= 0)
		return -1;
	ret = mbedtls_ssl_write(&s->mssl, (const unsigned char *)buf,
				(size_t)num);
	if (ret > 0)
		return ret;
	s->last_mbedtls_err = ret;
	if (ret != MBEDTLS_ERR_SSL_WANT_READ &&
	    ret != MBEDTLS_ERR_SSL_WANT_WRITE)
		err_push(ret);
	return -1;
}

int hontoh_shim_SSL_shutdown(SSL *ssl)
{
	struct ssl_st *s = (struct ssl_st *)ssl;
	int ret;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return -1;
	if (s->shutdown_done)
		return 1;
	s->shutdown_done = 1;
	ret = mbedtls_ssl_close_notify(&s->mssl);
	/* One try, no waiting: tls.c shuts down with the socket about to
	 * close.  A WANT_* or a dead peer is not an error worth reporting. */
	if (ret == 0)
		return 1;
	return 0;
}

int hontoh_shim_SSL_get_error(const SSL *ssl, int ret)
{
	const struct ssl_st *s = (const struct ssl_st *)ssl;
	int err, eagain;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return SSL_ERROR_SYSCALL;
	if (ret > 0)
		return SSL_ERROR_NONE;

	err = s->last_mbedtls_err;
	switch (err) {
	case 0:
		return SSL_ERROR_SYSCALL;
	case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
	case MBEDTLS_ERR_SSL_CONN_EOF:
		return SSL_ERROR_ZERO_RETURN;
	case MBEDTLS_ERR_SSL_TIMEOUT:
		return SSL_ERROR_SYSCALL;
	default:
		break;
	}

	if (err == MBEDTLS_ERR_SSL_WANT_READ ||
	    err == MBEDTLS_ERR_SSL_WANT_WRITE) {
		/* EAGAIN on a blocking fd is a timeout, and tls.c's timeout
		 * message is written against SSL_ERROR_SYSCALL + errno.  On a
		 * genuinely nonblocking fd, report the WANT_* code like
		 * OpenSSL would. */
		eagain = (s->last_errno == EAGAIN ||
			  s->last_errno == EWOULDBLOCK);
		if (eagain && !s->nonblock)
			return SSL_ERROR_SYSCALL;
		return err == MBEDTLS_ERR_SSL_WANT_READ ?
		       SSL_ERROR_WANT_READ : SSL_ERROR_WANT_WRITE;
	}

	if (err == SHIM_ERR_NET_RECV || err == SHIM_ERR_NET_SEND ||
	    err == SHIM_ERR_CONN_RESET)
		return SSL_ERROR_SYSCALL;

	/* Everything else is a protocol/crypto failure with the reason in the
	 * ERR queue (pushed by the entry point that hit it). */
	return SSL_ERROR_SSL;
}

long hontoh_shim_SSL_get_verify_result(const SSL *ssl)
{
	const struct ssl_st *s = (const struct ssl_st *)ssl;
	uint32_t flags;

	if (!s || s->magic != SHIM_MAGIC_SSL)
		return X509_V_ERR_APPLICATION_VERIFICATION;

	flags = mbedtls_ssl_get_verify_result(&s->mssl);
	/* (uint32_t)-1 = "no verification ran"; 0 = clean.  Either way, if
	 * the adapter recorded flags during a failed handshake (it can, when
	 * a reject aborts the chain walk before the merge), prefer those. */
	if (flags == 0 || flags == (uint32_t)-1) {
		if (s->last_verify_flags != 0)
			return s->last_verify_error;
		return X509_V_OK;
	}
	return (long)shim_flags_to_x509(flags);
}

const char *hontoh_shim_OpenSSL_version(int type)
{
	(void)type;	/* OPENSSL_VERSION (0) is the only caller */
	return SHIM_VERSION_TEXT;
}
