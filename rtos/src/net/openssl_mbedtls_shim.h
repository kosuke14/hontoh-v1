/*
 * Hontoh RTOS - OpenSSL-API-compatible shim over the vendored mbedTLS.
 *
 * sonix-player's src/system/net/tls.c speaks a small, stable subset of the
 * OpenSSL 1.1/3.x API through a function-pointer table (struct openssl_api,
 * filled at run time by dlsym() on the host).  On the bare-metal image there
 * is no libssl.so to dlopen, so this shim provides exactly that subset as
 * link-time functions with the same signatures, backed by the vendored
 * Mbed TLS 3.6.8 (rtos/third_party/mbedtls).
 *
 * Every entry point is prefixed hontoh_shim_ so that no object in the image
 * can accidentally resolve a real OpenSSL symbol against us; tls.c binds the
 * table member-by-member under HONTOH_RTOS.
 *
 * Semantics that tls.c depends on (see rtos/docs/TLS.md for the full map):
 *   - EAGAIN on the (blocking, SO_RCVTIMEO-bounded) socket fd surfaces as
 *     SSL_ERROR_SYSCALL with errno intact, NOT SSL_ERROR_WANT_READ/WRITE --
 *     that is what tls.c's timeout messages are written against.  A fd that
 *     really is nonblocking (fcntl(F_GETFL) says O_NONBLOCK, or
 *     hontoh_shim_ssl_set_nonblock() was called) gets the WANT_* codes.
 *   - clean EOF (close_notify or plain EOF from recv()) -> SSL_ERROR_ZERO_RETURN
 *   - verification failure -> SSL_ERROR_SSL plus a populated ERR queue, while
 *     SSL_get_verify_result() keeps reporting the X509_V_* cause
 *   - the OpenSSL-style preverify callback sees a shim X509_STORE_CTX whose
 *     get_error/set_error read and CLEAR the pending error, so a relaxed-mode
 *     callback that sets X509_V_OK really lets the handshake finish.
 *
 * All types use the same struct tags tls.c restates (ssl_st, ssl_ctx_st,
 * ssl_method_st, x509_store_ctx_st), so the typedefs can appear in both
 * files; C11 permits identical typedef redefinition.
 */
#ifndef HONTOH_OPENSSL_MBEDTLS_SHIM_H
#define HONTOH_OPENSSL_MBEDTLS_SHIM_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- opaque types, same tags as tls.c's local declarations ---------------- */

typedef struct ssl_method_st SSL_METHOD;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct x509_store_ctx_st X509_STORE_CTX;

/* ---- constants, with the values tls.c restates (guarded to keep both
 *      translations units in agreement rather than fighting over them) ------- */

#ifndef SSL_VERIFY_NONE
#define SSL_VERIFY_NONE 0x00
#endif
#ifndef SSL_VERIFY_PEER
#define SSL_VERIFY_PEER 0x01
#endif

#ifndef SSL_CTRL_SET_TLSEXT_HOSTNAME
#define SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#endif
#ifndef SSL_CTRL_SET_MIN_PROTO_VERSION
#define SSL_CTRL_SET_MIN_PROTO_VERSION 123
#endif
#ifndef SSL_CTRL_SET_MAX_PROTO_VERSION
#define SSL_CTRL_SET_MAX_PROTO_VERSION 124
#endif
#ifndef SSL_CTRL_SET_GROUPS_LIST
#define SSL_CTRL_SET_GROUPS_LIST 92
#endif
#ifndef TLSEXT_NAMETYPE_host_name
#define TLSEXT_NAMETYPE_host_name 0
#endif
#ifndef TLS1_2_VERSION
#define TLS1_2_VERSION 0x0303
#endif
#ifndef TLS1_3_VERSION
#define TLS1_3_VERSION 0x0304
#endif

#ifndef SSL_ERROR_NONE
#define SSL_ERROR_NONE 0
#define SSL_ERROR_SSL 1
#define SSL_ERROR_WANT_READ 2
#define SSL_ERROR_WANT_WRITE 3
#define SSL_ERROR_X509_LOOKUP 4
#define SSL_ERROR_SYSCALL 5
#define SSL_ERROR_ZERO_RETURN 6
#endif

#ifndef X509_V_OK
/* The X509_V_* values tls.c distinguishes, plus the ones the shim maps
 * mbedTLS verification flags onto.  All are OpenSSL's stable numbers. */
#define X509_V_OK 0
#define X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT 2
#define X509_V_ERR_CERT_SIGNATURE_FAILURE 7
#define X509_V_ERR_CERT_NOT_YET_VALID 9
#define X509_V_ERR_CERT_HAS_EXPIRED 10
#define X509_V_ERR_CRL_NOT_YET_VALID 11
#define X509_V_ERR_CRL_HAS_EXPIRED 12
#define X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT 18
#define X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN 19
#define X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY 20
#define X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE 21
#define X509_V_ERR_CERT_CHAIN_TOO_LONG 22
#define X509_V_ERR_CERT_REVOKED 23
#define X509_V_ERR_INVALID_CA 24
#define X509_V_ERR_PATH_LENGTH_EXCEEDED 25
#define X509_V_ERR_INVALID_PURPOSE 26
#define X509_V_ERR_CERT_UNTRUSTED 27
#define X509_V_ERR_CERT_REJECTED 28
#define X509_V_ERR_UNHANDLED_CRITICAL_EXTENSION 34
#define X509_V_ERR_KEYUSAGE_NO_CERTSIGN 32
#define X509_V_ERR_APPLICATION_VERIFICATION 50
#define X509_V_ERR_HOSTNAME_MISMATCH 62
#define X509_V_ERR_IP_ADDRESS_MISMATCH 64
#endif

/* ---- one-time initialisation ---------------------------------------------- */

/* Called from tls.c's load_symbols() instead of dlopen/dlsym.  Wires the PSA
 * crypto subsystem (needed by TLS 1.3) and the entropy/DRBG pair; idempotent.
 * Returns 0 on success. */
int hontoh_shim_init(void);

/* ---- the API subset tls.c binds into struct openssl_api -------------------- */

const SSL_METHOD *hontoh_shim_TLS_client_method(void);
SSL_CTX *hontoh_shim_SSL_CTX_new(const SSL_METHOD *method);
void hontoh_shim_SSL_CTX_free(SSL_CTX *ctx);
void hontoh_shim_SSL_CTX_set_verify(SSL_CTX *ctx, int mode, void *callback);
int hontoh_shim_SSL_CTX_load_verify_locations(SSL_CTX *ctx, const char *file,
					      const char *path);
int hontoh_shim_SSL_CTX_set_default_verify_paths(SSL_CTX *ctx);
long hontoh_shim_SSL_CTX_ctrl(SSL_CTX *ctx, int cmd, long larg, void *parg);
SSL *hontoh_shim_SSL_new(SSL_CTX *ctx);
void hontoh_shim_SSL_free(SSL *ssl);
void hontoh_shim_SSL_set_verify(SSL *ssl, int mode,
				int (*callback)(int ok, X509_STORE_CTX *ctx));
int hontoh_shim_SSL_set_fd(SSL *ssl, int fd);
long hontoh_shim_SSL_ctrl(SSL *ssl, int cmd, long larg, void *parg);
int hontoh_shim_SSL_set1_host(SSL *ssl, const char *hostname);
int hontoh_shim_SSL_CTX_set_cipher_list(void *ctx, const char *str);
int hontoh_shim_SSL_CTX_set_ciphersuites(void *ctx, const char *str);
int hontoh_shim_SSL_connect(SSL *ssl);
int hontoh_shim_SSL_read(SSL *ssl, void *buf, int num);
int hontoh_shim_SSL_write(SSL *ssl, const void *buf, int num);
int hontoh_shim_SSL_shutdown(SSL *ssl);
int hontoh_shim_SSL_get_error(const SSL *ssl, int ret);
long hontoh_shim_SSL_get_verify_result(const SSL *ssl);

unsigned long hontoh_shim_ERR_get_error(void);
void hontoh_shim_ERR_error_string_n(unsigned long e, char *buf, size_t len);
const char *hontoh_shim_X509_verify_cert_error_string(long n);
long hontoh_shim_X509_STORE_CTX_get_error(X509_STORE_CTX *ctx);
void hontoh_shim_X509_STORE_CTX_set_error(X509_STORE_CTX *ctx, int err);
const char *hontoh_shim_OpenSSL_version(int type);

/* ---- extras only the HONTOH_RTOS build uses --------------------------------- */

/* Parse the PEM trust anchors compiled into the image (rtos/src/net/
 * ca_bundle.c) into the context's store.  1 on success, 0 on failure. */
int hontoh_shim_SSL_CTX_load_embedded_ca(SSL_CTX *ctx);

/* Declare the fd nonblocking so WANT_READ/WRITE (not SYSCALL) is reported on
 * EAGAIN.  SSL_set_fd() probes fcntl(F_GETFL) itself; this is for stacks
 * whose fds the probe cannot see through.  Returns 1. */
int hontoh_shim_ssl_set_nonblock(SSL *ssl, int nonblock);

/* The embedded CA bundle (PEM, NUL-terminated).  Never NULL; *len excludes
 * the terminator.  Generated from sonix-packer/assets/V1/etc/ssl/cert.pem by
 * rtos/src/net/gen_ca_bundle.py. */
const unsigned char *hontoh_ca_bundle(size_t *len);

#ifdef __cplusplus
}
#endif

#endif /* HONTOH_OPENSSL_MBEDTLS_SHIM_H */
