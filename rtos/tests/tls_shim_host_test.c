/*
 * Host test for the HONTOH_RTOS TLS stack: the OpenSSL-API shim
 * (rtos/src/net/openssl_mbedtls_shim.c) over the vendored mbedTLS
 * (rtos/third_party/mbedtls), plus the embedded CA bundle
 * (rtos/src/net/ca_bundle.c).
 *
 * NOT part of any firmware build.  Run on a POSIX host (the shim and the
 * vendored library are portable C; the MIPS-only entropy source is replaced
 * by /dev/urandom below):
 *
 *   cc -O2 -Wall -Wno-comment -I rtos/include -I rtos/src/net \
 *      -I rtos/third_party/mbedtls/include \
 *      -o /tmp/tls_shim_host_test \
 *      rtos/tests/tls_shim_host_test.c rtos/src/net/openssl_mbedtls_shim.c \
 *      rtos/src/net/ca_bundle.c rtos/third_party/mbedtls/library/*.c \
 *      -lpthread
 *   /tmp/tls_shim_host_test
 *
 * The live-handshake section drives `openssl s_server` (CLI only) with a
 * throwaway self-signed certificate and exercises the exact semantics
 * sonix-player/src/system/net/tls.c depends on: strict verification, the
 * relaxed preverify callback with X509_STORE_CTX_set_error(X509_V_OK)
 * clearing, hostname checking, SNI, both protocol versions, and the fd
 * EAGAIN -> SSL_ERROR_SYSCALL mapping.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/entropy.h>

#include "openssl_mbedtls_shim.h"

static int g_failures;

#define CHECK(cond, name)                                                  \
	do {                                                               \
		if (cond) {                                                \
			printf("ok   %s\n", name);                         \
		} else {                                                   \
			printf("FAIL %s\n", name);                         \
			g_failures++;                                      \
		}                                                          \
	} while (0)

/* ---- host entropy (the target uses hontoh_entropy.c) ----------------------- */

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len,
			  size_t *olen)
{
	FILE *f = fopen("/dev/urandom", "rb");
	size_t got = 0;

	(void)data;
	if (f) {
		got = fread(output, 1, len, f);
		fclose(f);
	}
	*olen = got;
	return got == len ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

/* ---- the relaxed callback, copied from tls.c's semantics -------------------- */

static int forgiven_in_relaxed(long verify)
{
	switch (verify) {
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
	case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
	case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
	case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
	case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
	case X509_V_ERR_CERT_UNTRUSTED:
		return 1;
	default:
		return 0;
	}
}

static long g_cb_last_error = -1;
static int g_cb_calls;

static int relaxed_verify_cb(int preverify_ok, X509_STORE_CTX *ctx)
{
	long verify;

	g_cb_calls++;
	if (preverify_ok)
		return 1;
	verify = hontoh_shim_X509_STORE_CTX_get_error(ctx);
	g_cb_last_error = verify;
	if (!forgiven_in_relaxed(verify))
		return 0;
	/* Clearing the error is what makes the rest of the stack agree --
	 * exactly what tls.c's relaxed_verify_cb does. */
	hontoh_shim_X509_STORE_CTX_set_error(ctx, X509_V_OK);
	return 1;
}

/* ---- small helpers ----------------------------------------------------------- */

static int tcp_connect(const char *ip, int port, int timeout_ms)
{
	struct sockaddr_in sa;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct timeval tv = { .tv_sec = timeout_ms / 1000,
			      .tv_usec = (timeout_ms % 1000) * 1000 };

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, ip, &sa.sin_addr);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static SSL *handshake(SSL_CTX *ctx, int fd, const char *host, int relaxed,
		      int *out_ret)
{
	SSL *ssl = hontoh_shim_SSL_new(ctx);

	*out_ret = -1;
	if (!ssl)
		return NULL;
	hontoh_shim_SSL_ctrl(ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME,
			     TLSEXT_NAMETYPE_host_name, (void *)host);
	hontoh_shim_SSL_set1_host(ssl, host);
	if (relaxed)
		hontoh_shim_SSL_set_verify(ssl, SSL_VERIFY_PEER,
					   relaxed_verify_cb);
	if (hontoh_shim_SSL_set_fd(ssl, fd) != 1) {
		hontoh_shim_SSL_free(ssl);
		return NULL;
	}
	*out_ret = hontoh_shim_SSL_connect(ssl);
	if (*out_ret != 1) {
		printf("     (connect ret=%d verify=%ld ssl_err=%d errno=%d)\n",
		       *out_ret,
		       hontoh_shim_SSL_get_verify_result(ssl),
		       hontoh_shim_SSL_get_error(ssl, *out_ret), errno);
		hontoh_shim_SSL_free(ssl);
		return NULL;
	}
	return ssl;
}

/* ---- embedded bundle / context configuration --------------------------------- */

static void test_bundle_and_config(void)
{
	SSL_CTX *ctx = hontoh_shim_SSL_CTX_new(
		hontoh_shim_TLS_client_method());
	size_t len = 0;
	const unsigned char *pem = hontoh_ca_bundle(&len);
	FILE *f;
	int n_certs = 0;
	const char *p;

	CHECK(ctx != NULL, "SSL_CTX_new");
	CHECK(pem != NULL && len > 100000, "embedded CA bundle present");

	for (p = (const char *)pem;
	     (p = strstr(p, "-----BEGIN CERTIFICATE-----")) != NULL; p++)
		n_certs++;
	printf("     (embedded bundle: %d certificates, %zu bytes)\n", n_certs,
	       len);
	CHECK(n_certs > 100, "embedded bundle holds the Mozilla set");

	CHECK(hontoh_shim_SSL_CTX_load_embedded_ca(ctx) == 1,
	      "embedded bundle parses into the trust store");

	/* Same bundle through the file path. */
	f = fopen("/tmp/tls_shim_host_test_ca.pem", "wb");
	if (f) {
		fwrite(pem, 1, len, f);
		fclose(f);
	}
	CHECK(hontoh_shim_SSL_CTX_load_verify_locations(
		      ctx, "/tmp/tls_shim_host_test_ca.pem", NULL) == 1,
	      "file-based load_verify_locations");

	CHECK(hontoh_shim_SSL_CTX_set_cipher_list(
		      (void *)ctx,
		      "ECDHE-RSA-AES128-GCM-SHA256:NOT-A-REAL-CIPHER") == 1,
	      "cipher list maps (unknown names skipped)");
	CHECK(hontoh_shim_SSL_CTX_set_ciphersuites(
		      (void *)ctx, "TLS_AES_128_GCM_SHA256") == 1,
	      "TLS 1.3 ciphersuite list maps");
	CHECK(hontoh_shim_SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MIN_PROTO_VERSION,
				       TLS1_2_VERSION, NULL) == 1,
	      "min protocol version ctrl");
	CHECK(hontoh_shim_SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MAX_PROTO_VERSION,
				       TLS1_3_VERSION, NULL) == 1,
	      "max protocol version ctrl");
	CHECK(hontoh_shim_SSL_CTX_ctrl(ctx, SSL_CTRL_SET_GROUPS_LIST, 0,
				       (void *)"X25519:P-256:P-384") == 1,
	      "groups list maps");
	CHECK(hontoh_shim_SSL_CTX_set_default_verify_paths(ctx) == 0,
	      "no filesystem default paths on bare metal (honest 0)");
	CHECK(hontoh_shim_ERR_get_error() == 0, "ERR queue empty when clean");

	/* Error strings for the codes tls.c switches on. */
	CHECK(strcmp(hontoh_shim_X509_verify_cert_error_string(
			     X509_V_ERR_CERT_HAS_EXPIRED),
		     "certificate has expired") == 0,
	      "error string: expired");
	CHECK(strcmp(hontoh_shim_X509_verify_cert_error_string(
			     X509_V_ERR_HOSTNAME_MISMATCH),
		     "hostname mismatch") == 0,
	      "error string: hostname mismatch");

	hontoh_shim_SSL_CTX_free(ctx);
}

/* ---- live handshakes against openssl s_server --------------------------------- */

#define TEST_PORT 18443
#define TEST_PORT_S "18443"

/* Generates the throwaway self-signed server certificate once. */
static int ensure_server_cert(void)
{
	static int done;

	if (done)
		return 0;
	if (system("openssl req -x509 -newkey rsa:2048 -nodes "
		   "-keyout /tmp/tls_shim_srv.key "
		   "-out /tmp/tls_shim_srv.pem -days 30 "
		   "-subj '/CN=localhost' "
		   "-addext 'subjectAltName=DNS:localhost' "
		   ">/dev/null 2>&1") != 0)
		return -1;
	done = 1;
	return 0;
}

/* Generates a throwaway self-signed server cert (CA:true so it can anchor
 * itself) and starts s_server; returns 0 when the port answers. */
static int start_server(int tls12)
{
	char cmd[512];
	int i, fd = -1;

	if (ensure_server_cert() != 0)
		return -1;
	/* A leftover s_server from an earlier run would still hold the port
	 * (serving a stale certificate) while the new one fails to bind, so
	 * clear the port first.  pkill's "nothing matched" exit is fine. */
	{
		int pkill_rc = system("pkill -f 's_server -accept " TEST_PORT_S
				      "' 2>/dev/null");

		(void)pkill_rc;
	}
	usleep(200 * 1000);
	snprintf(cmd, sizeof(cmd),
		 "sh -c 'exec openssl s_server -accept %d -quiet -www "
		 "%s -cert /tmp/tls_shim_srv.pem "
		 "-key /tmp/tls_shim_srv.key -no_dhe' "
		 ">/dev/null 2>&1 &",
		 TEST_PORT, tls12 ? "-tls1_2" : "");
	if (system(cmd) != 0)
		return -1;
	for (i = 0; i < 50; i++) {	/* up to ~2.5 s for s_server */
		fd = tcp_connect("127.0.0.1", TEST_PORT, 500);
		if (fd >= 0) {
			close(fd);	/* readiness probe only */
			usleep(100 * 1000);
			return 0;
		}
		usleep(50 * 1000);
	}
	return -1;
}

/* A plain listener that never speaks TLS: for the fd-timeout test. */
static int start_deaf_listener(void)
{
	struct sockaddr_in sa;
	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;

	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(TEST_PORT + 1);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    listen(lfd, 1) != 0) {
		close(lfd);
		return -1;
	}
	return lfd;
}

static void test_live_handshakes(void)
{
	SSL_CTX *strict, *empty;
	int fd, ret;
	SSL *ssl;

	if (ensure_server_cert() != 0) {
		printf("SKIP live handshakes (openssl CLI unavailable)\n");
		return;
	}

	strict = hontoh_shim_SSL_CTX_new(hontoh_shim_TLS_client_method());
	empty = hontoh_shim_SSL_CTX_new(hontoh_shim_TLS_client_method());

	/* `strict` trusts both the world (embedded) and the throwaway
	 * self-signed server cert, so a clean handshake can succeed. */
	hontoh_shim_SSL_CTX_load_embedded_ca(strict);
	hontoh_shim_SSL_CTX_load_verify_locations(strict,
						  "/tmp/tls_shim_srv.pem",
						  NULL);

	/* 1. Strict, trust store covers the server, TLS 1.3, data flows. */
	if (start_server(0) == 0) {
		fd = tcp_connect("127.0.0.1", TEST_PORT, 5000);
		ssl = handshake(strict, fd, "localhost", 0, &ret);
		CHECK(ssl != NULL, "strict TLS 1.3 handshake succeeds");
		if (ssl) {
			char buf[512];
			int n, total = 0;

			CHECK(hontoh_shim_SSL_write(
				      ssl, "GET / HTTP/1.0\r\n\r\n", 18) == 18,
			      "SSL_write after handshake");
			while (total < (int)sizeof(buf) - 1 &&
			       (n = hontoh_shim_SSL_read(
					ssl, buf + total,
					(int)sizeof(buf) - 1 - total)) > 0)
				total += n;
			buf[total > 0 ? total : 0] = '\0';
			CHECK(total > 0 && strstr(buf, "HTTP") != NULL,
			      "SSL_read returns the server's response");
			hontoh_shim_SSL_shutdown(ssl);
			hontoh_shim_SSL_free(ssl);
		}
		if (fd >= 0)
			close(fd);
	} else {
		printf("SKIP strict TLS 1.3 (openssl CLI unavailable)\n");
	}

	/* 2. Strict, TLS 1.2. */
	if (start_server(1) == 0) {
		fd = tcp_connect("127.0.0.1", TEST_PORT, 5000);
		ssl = handshake(strict, fd, "localhost", 0, &ret);
		CHECK(ssl != NULL, "strict TLS 1.2 handshake succeeds");
		if (ssl)
			hontoh_shim_SSL_free(ssl);
		if (fd >= 0)
			close(fd);
	} else {
		printf("SKIP strict TLS 1.2 (openssl CLI unavailable)\n");
	}

	/* 3. Strict, wrong hostname: must fail with the name mismatch -- the
	 * code tls.c's localized message keys on. */
	if (start_server(0) == 0) {
		fd = tcp_connect("127.0.0.1", TEST_PORT, 5000);
		if (fd >= 0) {
			SSL *s2 = hontoh_shim_SSL_new(strict);

			hontoh_shim_SSL_ctrl(s2, SSL_CTRL_SET_TLSEXT_HOSTNAME,
					     TLSEXT_NAMETYPE_host_name,
					     (void *)"wrong.example.com");
			hontoh_shim_SSL_set1_host(s2, "wrong.example.com");
			hontoh_shim_SSL_set_fd(s2, fd);
			CHECK(hontoh_shim_SSL_connect(s2) != 1,
			      "handshake fails on hostname mismatch");
			CHECK(hontoh_shim_SSL_get_verify_result(s2) ==
				      X509_V_ERR_HOSTNAME_MISMATCH,
			      "verify result is HOSTNAME_MISMATCH");
			hontoh_shim_SSL_free(s2);
			close(fd);
		}
	}

	/* 4. Strict, empty trust store, self-signed server: fail, and the
	 * verify result must be one of the chain-trust errors (the shim maps
	 * mbedTLS NOT_TRUSTED to UNABLE_TO_GET_ISSUER_CERT_LOCALLY). */
	if (start_server(0) == 0) {
		fd = tcp_connect("127.0.0.1", TEST_PORT, 5000);
		if (fd >= 0) {
			SSL *s2 = hontoh_shim_SSL_new(empty);

			hontoh_shim_SSL_ctrl(s2, SSL_CTRL_SET_TLSEXT_HOSTNAME,
					     TLSEXT_NAMETYPE_host_name,
					     (void *)"localhost");
			hontoh_shim_SSL_set1_host(s2, "localhost");
			hontoh_shim_SSL_set_fd(s2, fd);
			CHECK(hontoh_shim_SSL_connect(s2) != 1,
			      "strict handshake fails against empty store");
			CHECK(hontoh_shim_SSL_get_verify_result(s2) ==
			      X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY,
			      "verify result is the untrusted-issuer error");
			hontoh_shim_SSL_free(s2);
			close(fd);
		}
	}

	/* 5. Relaxed, empty store, self-signed server: the callback forgives
	 * the chain error by clearing it and the handshake completes.  This
	 * is the "no bundle found, tls_verify = relaxed" path of tls.c. */
	g_cb_calls = 0;
	g_cb_last_error = -1;
	if (start_server(0) == 0) {
		fd = tcp_connect("127.0.0.1", TEST_PORT, 5000);
		ssl = handshake(empty, fd, "localhost", 1, &ret);
		CHECK(ssl != NULL,
		      "relaxed callback lets a self-signed server through");
		CHECK(g_cb_calls > 0 && g_cb_last_error ==
			      X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY,
		      "callback saw the untrusted-issuer error");
		if (ssl) {
			char buf[256];

			hontoh_shim_SSL_write(ssl, "GET / HTTP/1.0\r\n\r\n",
					      18);
			CHECK(hontoh_shim_SSL_read(ssl, buf,
						   sizeof(buf) - 1) > 0,
			      "relaxed connection carries data");
			CHECK(hontoh_shim_SSL_get_verify_result(ssl) ==
				      X509_V_OK,
			      "verify result clean after callback cleared it");
			hontoh_shim_SSL_free(ssl);
		}
		if (fd >= 0)
			close(fd);
	}

	/* 6. EAGAIN on a blocking fd (SO_RCVTIMEO fires during the handshake
	 * against a listener that never answers) maps to SSL_ERROR_SYSCALL
	 * with errno intact -- what tls.c's timeout message keys on. */
	{
		int lfd = start_deaf_listener();

		if (lfd >= 0) {
			fd = tcp_connect("127.0.0.1", TEST_PORT + 1, 300);
			if (fd >= 0) {
				SSL_CTX *c = hontoh_shim_SSL_CTX_new(
					hontoh_shim_TLS_client_method());
				SSL *s = hontoh_shim_SSL_new(c);

				hontoh_shim_SSL_set_fd(s, fd);
				(void)hontoh_shim_SSL_connect(s);
				CHECK(hontoh_shim_SSL_get_error(s, -1) ==
					      SSL_ERROR_SYSCALL &&
				      errno == EAGAIN,
				      "EAGAIN on a blocking fd reports SYSCALL+EAGAIN");
				hontoh_shim_SSL_free(s);
				hontoh_shim_SSL_CTX_free(c);
				close(fd);
			}
			close(lfd);
		}
	}

	hontoh_shim_SSL_CTX_free(strict);
	hontoh_shim_SSL_CTX_free(empty);
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IONBF, 0);

	printf("== %s ==\n", hontoh_shim_OpenSSL_version(0));
	test_bundle_and_config();
	test_live_handshakes();

	if (g_failures == 0) {
		printf("ALL TESTS PASSED\n");
		return 0;
	}
	printf("%d TEST(S) FAILED\n", g_failures);
	return 1;
}
