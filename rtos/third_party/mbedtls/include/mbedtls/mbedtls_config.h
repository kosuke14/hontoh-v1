/**
 * \file mbedtls_config.h
 *
 * \brief Hontoh RTOS configuration for the vendored Mbed TLS 3.6.8 LTS.
 *
 * This file REPLACES upstream include/mbedtls/mbedtls_config.h.  It is the
 * single configuration translation unit for the bare-metal player image:
 * a TLS 1.2 + 1.3 CLIENT, with everything the X.509 chain verification of
 * that client needs (parse, RSA, ECDSA, ECDH) and nothing it does not
 * (no server, no DTLS, no file I/O, no sockets, no timing/alarm, no
 * self-signed cert generation).
 *
 * Platform assumptions (all provided by the player build, never by Linux):
 *   - malloc/free/calloc/realloc  rtos/src/runtime/heap.c (freestanding heap)
 *   - time()/gmtime_r()/gettimeofday()  rtos/player/glue_time.c (OST + pinned
 *     2027-01-01 wall clock; good enough for notBefore/notAfter checks)
 *   - pthread_mutex_*  kernel/compat/tron_pthread.c (MBEDTLS_THREADING_PTHREAD)
 *   - entropy  mbedtls_hardware_poll() in rtos/src/net/hontoh_entropy.c
 *     (MBEDTLS_ENTROPY_HARDWARE_ALT; MBEDTLS_NO_PLATFORM_ENTROPY: there is no
 *     /dev/urandom on bare metal)
 *
 * Deliberately NOT enabled: MBEDTLS_NET_C (the shim talks to the socket fd
 * itself), MBEDTLS_TIMING_C (no alarm(), DTLS only), MBEDTLS_FS_IO
 * (the shim reads files through the player's stdio glue and hands memory
 * buffers to mbedtls_x509_crt_parse), MBEDTLS_HAVE_ASM (no MIPS asm paths
 * upstream), MBEDTLS_USE_PSA_CRYPTO (TLS 1.2 keeps the legacy pk path; PSA
 * is used only where TLS 1.3 requires it).
 */

/*
 *  Copyright The Mbed TLS Contributors
 *  SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */

#ifndef MBEDTLS_MBEDTLS_CONFIG_H
#define MBEDTLS_MBEDTLS_CONFIG_H

/* ---- System support ------------------------------------------------------ */

/* Wall clock exists (glue_time): certificate validity windows are checked. */
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE

/* ---- Entropy / DRBG ------------------------------------------------------ */

#define MBEDTLS_ENTROPY_C
/* No /dev/urandom: the only entropy source is mbedtls_hardware_poll(). */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_CTR_DRBG_C

/* ---- Crypto primitives --------------------------------------------------- */

#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES      /* keep the tables in .rodata, not RAM */
#define MBEDTLS_AES_FEWER_TABLES    /* one table set; MIPS is not AES-bound */
#define MBEDTLS_GCM_C
#define MBEDTLS_CCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CMAC_C              /* PSA MAC completeness, tiny */

#define MBEDTLS_MD_C
#define MBEDTLS_MD5_C               /* legacy RSA-MD5 signatures in old chains */
#define MBEDTLS_SHA1_C              /* legacy X.509 signatures */
#define MBEDTLS_SHA256_C            /* TLS 1.2 PRF-SHA256, TLS 1.3 mandatory */
#define MBEDTLS_SHA384_C            /* SHA-384 suites and SHA-384-signed certs */
#define MBEDTLS_SHA512_C            /* SHA-512 signatures (3.6 splits 384/512) */
#define MBEDTLS_HKDF_C              /* TLS 1.3 key schedule (via PSA) */

#define MBEDTLS_BIGNUM_C
#define MBEDTLS_GENPRIME            /* small; some RSA/PSA paths reference it */

#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15           /* TLS 1.2 RSA key exchange + RSA certs */
#define MBEDTLS_PKCS1_V21           /* RSA-PSS signatures in modern chains */
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT

#define MBEDTLS_ECP_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED

/* ---- PK / X.509 ---------------------------------------------------------- */

#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PK_WRITE_C          /* referenced by pkparse/PSA import paths */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_OID_C

#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_CRL_PARSE_C
#define MBEDTLS_X509_CHECK_KEY_USAGE_C
#define MBEDTLS_X509_CHECK_EXTENDED_KEY_USAGE_C
/* The shim anchors verification through mbedtls_ssl_conf_ca_cb() so that an
 * empty trust store still runs the verification (and its per-certificate
 * callback) instead of failing early with CA_CHAIN_REQUIRED -- that is what
 * lets tls.c's relaxed mode reach a self-signed server even when no CA
 * bundle could be found at all. */
#define MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK

/* ---- TLS ----------------------------------------------------------------- */

#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3

/* TLS 1.2 key exchanges: the three a modern server offers.  No static-ECDH,
 * no DHE (needs DHM/bignum modexp at handshake time), no PSK (no identities
 * provisioned).  Covers ECDHE-RSA/ECDHE-ECDSA GCM+CBC suites and the plain
 * RSA suites. */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_RSA_ENABLED

/* TLS 1.3 key exchange: certificate-based (ECDSA/RSA) only. No PSK modes:
 * nothing in the player provisions PSK identities. */
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED

/* Middlebox compatibility mode: several real-world CDNs still choke on a
 * middlebox-unfriendly TLS 1.3 ClientHello ( CCS after Finished ). */
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE

/* Client-side SNI (mbedtls_ssl_set_hostname() sends the extension and uses
 * the same name for the certificate check). */
#define MBEDTLS_SSL_SERVER_NAME_INDICATION

/* Parse (and ignore the contents of) server session tickets; servers that
 * hand out NewSessionTickets must not turn into protocol errors. */
#define MBEDTLS_SSL_SESSION_TICKETS

/* Keep the peer certificate around after the handshake (OpenSSL shim wants
 * the chain for diagnostics). */
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE

#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET

/* ---- PSA (required by TLS 1.3) ------------------------------------------- */

/* MBEDTLS_PSA_CRYPTO_CONFIG stays UNDEFINED: the PSA_WANT_* set is derived
 * from the legacy MBEDTLS_*_C options above by config_adjust_psa_from_legacy.h,
 * which covers HKDF(-extract/-expand), AEAD, ECDH and the key types TLS 1.3
 * uses. */
#define MBEDTLS_PSA_CRYPTO_C

/* ---- Platform / runtime -------------------------------------------------- */

#define MBEDTLS_PLATFORM_C
/* Default MBEDTLS_PLATFORM_STD_*: calloc/free from the freestanding heap.
 * No MBEDTLS_PLATFORM_MEMORY: direct stdlib calls, no function-pointer layer. */

/* Upstream mbedtls_platform_zeroize() calls explicit_bzero() when it sees
 * the build host's glibc >= 2.25 headers, which do not exist in this
 * freestanding image.  Provide our own (memset through a volatile pointer +
 * compiler barrier, same semantics) in rtos/src/net/openssl_mbedtls_shim.c. */
#define MBEDTLS_PLATFORM_ZEROIZE_ALT

/* pthread_mutex_t from the kernel compat layer protects the shared
 * entropy/CTR-DRBG state and PSA key slots across player tasks. */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD

/* Diagnostics: mbedtls_strerror() for the shim's ERR_error_string_n, and
 * mbedtls_ssl_conf_dbg() wiring (level 0 unless asked for). */
#define MBEDTLS_ERROR_C
#define MBEDTLS_DEBUG_C
#define MBEDTLS_VERSION_C

#endif /* MBEDTLS_MBEDTLS_CONFIG_H */
