# Hontoh RTOS — the TLS layer (mbedTLS behind an OpenSSL-API shim)

Status: **done and verified** — the bare-metal player's `https://` stack is
native and static: vendored mbedTLS 3.6.8 LTS + an OpenSSL-subset shim, no
dlopen, no rootfs, no Linux syscalls. The whole image
(`make -f rtos/player/Makefile all`) links with zero unresolved symbols from
the TLS layer; the only /tmp stubs left in the inventory belong to the
in-flight lwIP bring-up (its `hontoh_net_*` port hooks, not this layer).

## Why

`sonix-player/src/system/net/tls.c` speaks a small, frozen subset of the
OpenSSL 1.1/3.x API through a function-pointer table (`struct openssl_api`)
that the host/Linux build fills with `dlsym()`. On the bare-metal image there
is no `libssl.so` to open — `rtos/player/glue_dl.c` honestly refuses every
`dlopen()`. Rather than fork tls.c or fake a loader, the HONTOH_RTOS build
fills the *same table* from a linked-in shim with the same signatures, backed
by mbedTLS. The player code above the table does not change.

## What was added

```
rtos/third_party/mbedtls/               vendored mbedTLS 3.6.8 LTS
  library/*.c *.h                       all 109 units compiled (see Makefile)
  include/mbedtls/*.h include/psa/*.h   headers; mbedtls_config.h REPLACED by
                                        the Hontoh RTOS config (see below)
  LICENSE README.md                     Apache-2.0 OR GPL-2.0-or-later (dual);
                                        the image takes the Apache-2.0 option
rtos/src/net/
  openssl_mbedtls_shim.c .h             the OpenSSL-API subset shim
  hontoh_entropy.c                      mbedtls_hardware_poll() over OST+CP0
  ca_bundle.c                           GENERATED: the PEM trust anchors as
                                        .rodata (121 certificates, ~185 KB)
  gen_ca_bundle.py                      regenerates ca_bundle.c from
                                        sonix-packer/assets/V1/etc/ssl/cert.pem
rtos/tests/tls_shim_host_test.c         host test (see "Verification")
sonix-player/src/system/net/tls.c       HONTOH_RTOS-guarded edits only
rtos/player/Makefile                    additive: MBEDTLS_OBJS, TLS_SHIM_OBJS
```

## The shim's API map

Every `struct openssl_api` member tls.c binds, and what it does:

| OpenSSL call | shim behaviour |
|---|---|
| `TLS_client_method` | token; mbedTLS client/stream config built in `SSL_CTX_new` |
| `SSL_CTX_new/free` | one shared context: SSL config, trust store, entropy pool, CTR-DRBG. Reference-counted like OpenSSL — `SSL_new()` takes a reference, so tls.c's `reload()` can free the context under an in-flight connection and the last `SSL_free()` reaps it |
| `SSL_CTX_set_verify` | context-default verify mode/callback (tls.c passes NULL) |
| `SSL_CTX_load_verify_locations` | PEM file (or directory scan for `.pem`/`.crt`/`.cer`) through the VFS; parsed into the store |
| `SSL_CTX_set_default_verify_paths` | returns 0 — a bare image has no filesystem defaults; honesty in the CA log line |
| `SSL_CTX_ctrl` | `SET_MIN/MAX_PROTO_VERSION` (0x0303/0x0304 map 1:1 onto mbedTLS's version enum), `SET_GROUPS_LIST` (OpenSSL group names → IANA IDs; unknown names logged and skipped) |
| `SSL_new/free` | per-connection `mbedtls_ssl_context` |
| `SSL_set_verify` | per-connection override via `mbedtls_ssl_set_verify()`; takes precedence over the context default exactly as tls.c expects |
| `SSL_set_fd` | stores the fd; probes `fcntl(F_GETFL)` for O_NONBLOCK; installs recv/send BIO callbacks over the fd (forwarded by glue_net.c to the registered stack) |
| `SSL_ctrl(SET_TLSEXT_HOSTNAME)` and `SSL_set1_host` | both land on `mbedtls_ssl_set_hostname()` — in mbedTLS one call is SNI *and* the certificate name check, which matches how tls.c uses the two |
| `SSL_CTX_set_cipher_list` / `set_ciphersuites` | OpenSSL names → mbedTLS suite IDs; separate TLS 1.2 / 1.3 lists merged into the one list mbedTLS filters per version; unknown names are logged and skipped, never fatal |
| `SSL_connect` | `mbedtls_ssl_handshake()` loop; WANT_READ/WRITE propagate for the caller's `SSL_get_error()` |
| `SSL_read` / `SSL_write` | `mbedtls_ssl_read/write`; clean EOF (`PEER_CLOSE_NOTIFY`/`CONN_EOF`) → `SSL_ERROR_ZERO_RETURN` |
| `SSL_shutdown` | one `close_notify()` try, no waiting (tls.c frees right after) |
| `SSL_get_error` | reconstructed from the last mbedTLS status + the errno the fd callbacks recorded (see below) |
| `SSL_get_verify_result` | `mbedtls_ssl_get_verify_result()` flags → X509_V_* ; falls back to flags the adapter recorded during a failed handshake |
| `ERR_get_error` / `ERR_error_string_n` | small OpenSSL-style queue of mbedTLS error codes; `ERR_error_string_n` decodes via `mbedtls_strerror()` |
| `X509_verify_cert_error_string` | static strings for the X509_V_* set |
| `X509_STORE_CTX_get/set_error` | on the shim store-context the preverify callback sees: `set_error(X509_V_OK)` clears the pending mbedTLS flags, which is exactly what makes a relaxed callback's "accept" stick |
| `OpenSSL_version` | `"mbedTLS 3.6.8 (Hontoh OpenSSL-API shim)"` |

### Verification model

mbedTLS verifies the chain itself and reports per-certificate
`MBEDTLS_X509_BADCERT_*` flags through one callback per certificate. The shim
installs its own adapter as that callback: flags → `X509_V_*` error → a shim
`X509_STORE_CTX` exposed to tls.c's OpenSSL-style preverify callback → the
(possibly cleared) flags written back. mbedTLS accepts the chain only if no
flags remain, so a relaxed callback that sets `X509_V_OK` really finishes the
handshake; a callback that returns 0 aborts with
`MBEDTLS_ERR_X509_CERT_VERIFY_FAILED`, so strict mode fails exactly like a
native verification failure — with `SSL_get_verify_result()` still naming the
cause for tls.c's localized messages.

Flag mapping (priority order, most specific first): EXPIRED →
`CERT_HAS_EXPIRED`, FUTURE → `CERT_NOT_YET_VALID`, CN_MISMATCH →
`HOSTNAME_MISMATCH`, NOT_TRUSTED → `UNABLE_TO_GET_ISSUER_CERT_LOCALLY`,
MISSING/weak-alg → `CERT_REJECTED`, usage → `INVALID_PURPOSE`, other →
`APPLICATION_VERIFICATION`. The chain-trust errors all land in the family
tls.c forgives in relaxed mode.

### SSL_get_error and the fd

The player uses **blocking sockets with SO_RCVTIMEO/SO_SNDTIMEO**
(http.c sets them before handing the fd to tls.c). On such an fd, EAGAIN is
a timeout, and tls.c's timeout messages are written against
`SSL_ERROR_SYSCALL` + `errno` — so that is what the shim reports. A fd that
really is nonblocking (the `SSL_set_fd()` probe or
`hontoh_shim_ssl_set_nonblock()`) gets the OpenSSL-correct
`SSL_ERROR_WANT_READ/WRITE` instead. Clean EOF (`close_notify` or a plain
`recv() == 0`) maps to `SSL_ERROR_ZERO_RETURN`; `ECONNRESET`/`EPIPE` map to
`SSL_ERROR_SYSCALL` with errno intact; every other mbedTLS error is
`SSL_ERROR_SSL` with the reason pushed to the ERR queue.

### Trust anchoring and the empty store

With a loaded store, verification runs the plain `conf_ca_chain` path (zero
copy per handshake). While the store is empty, the shim arms
`mbedtls_ssl_conf_ca_cb()` with a callback that hands mbedTLS a fresh empty
chain (mbedTLS owns and frees whatever the callback returns). This matters:
with no anchor *and* `VERIFY_REQUIRED`, mbedTLS would otherwise abort the
handshake with `MBEDTLS_ERR_SSL_CA_CHAIN_REQUIRED` **before** the
per-certificate callback ever ran — and then tls.c's relaxed mode could not
reach a private self-signed server on a firmware without a bundle. (Note the
two setters are mutually exclusive; `mbedtls_ssl_conf_ca_cb(conf, NULL, NULL)`
also clears `ca_chain`.)

## mbedTLS configuration

`rtos/third_party/mbedtls/include/mbedtls/mbedtls_config.h` (replaces
upstream's file; every `library/*.c` is compiled and disabled features fold
away, `--gc-sections` drops what the image never reaches):

- **Protocols**: TLS 1.2 + 1.3, client only. Key exchanges: ECDHE-RSA,
  ECDHE-ECDSA, RSA (1.2); ephemeral certificate mode (1.3). No DHE (no DHM
  modexp on this CPU), no PSK (nothing provisions identities), no server,
  no DTLS.
- **Ciphers**: AES-GCM/CCM, ChaCha20-Poly1305, AES-CBC (compat); ECDHE
  P-256/P-384/P-521 + X25519; RSA PKCS#1 v1.5 + v2.1 (PSS, for cert chains).
- **Hashes**: SHA-256/384/512, SHA-1 and MD5 for legacy chains. NOTE:
  mbedTLS 3.6 splits SHA-384 out as its own `MBEDTLS_SHA384_C` — without it
  half the Mozilla bundle fails to parse with
  `X509 - Signature algorithm (oid) is unsupported`.
- **X.509**: CRT/CRL parse, key/ext-key usage checks, PEM parse,
  trusted-certificate-callback (for the empty-store path above).
- **PSA**: `MBEDTLS_PSA_CRYPTO_C` (TLS 1.3's key schedule), PSA wants derived
  from the legacy options; `psa_crypto_init()` runs in `hontoh_shim_init()`.
- **Platform**: `MBEDTLS_PLATFORM_C` with the default stdlib calloc/free (the
  freestanding heap), `MBEDTLS_PLATFORM_ZEROIZE_ALT` (upstream would call
  glibc's `explicit_bzero`), `MBEDTLS_THREADING_PTHREAD` (the kernel compat
  mutexes — the shim and the library must both compile with
  `-Ikernel/compat` and `-D_BITS_PTHREADTYPES_COMMON_H`, see the Makefile,
  so they see the µITRON pthread rather than the sysroot's), `HAVE_TIME` +
  `HAVE_TIME_DATE` (glue_time's pinned wall clock drives notBefore/notAfter
  checks), `MBEDTLS_ERROR_C` + `DEBUG_C`.
- **Off**: NET_C (the shim owns the fd), TIMING_C (no `alarm()`), FS_IO
  (files go through the player's stdio glue, memory buffers to the parser),
  `MBEDTLS_HAVE_ASM` (no MIPS asm upstream).

## CA bundle: how HTTPS verifies offline

`rtos/src/net/ca_bundle.c` embeds `sonix-packer/assets/V1/etc/ssl/cert.pem`
(the Mozilla store the Linux rootfs also installs at `/etc/ssl/cert.pem`) as
a const array — 121 certificates, ~185 KB of `.rodata`, NUL-terminated
because `mbedtls_x509_crt_parse()` needs the terminator *inside* `buflen` for
PEM input. tls.c's search order under HONTOH_RTOS:

1. `[network] ca_bundle` from the config (any VFS path)
2. `<card>/.local/cacert.pem` — refreshable without reflashing
3. **the embedded bundle** — new; verification works with no rootfs and no card
4. `/etc/ssl/cert.pem` and `/etc/ssl/certs/` (unchanged; works if the asset
   image carries them)

Refresh the embedded copy after updating the packer asset with
`python3 rtos/src/net/gen_ca_bundle.py`; the generated file is committed so
the image builds reproducibly from the tree.

## Entropy — security caveat

`rtos/src/net/hontoh_entropy.c` implements `mbedtls_hardware_poll()` from
`MBEDTLS_ENTROPY_HARDWARE_ALT`: a splitmix64 state stirred with
`x1600_ost_now_us()` (sub-microsecond free-running OS timer), the MIPS CP0
Count register (a second, unrelated oscillator phase) and call-to-call
timing jitter. Everything downstream (CTR-DRBG, PSA) treats it as an
entropy *source*, so the DRBG's per-source accounting is honest.

**This is timer-jitter entropy, not a hardware RNG.** At the very first
boot, before network or user activity, the true entropy of the seed may be
small (a boot-relative counter whose phase an attacker holding the firmware
can narrow). Handshakes in that window should be treated as encrypted but
not strongly unguessable. The planned fix is a dtrng driver in the platform
layer mixed into (or replacing) this one file — no other code changes.

## Apple GrandSlam

The player's ClientHello-shape knobs (`TLS_SHAPE_CIPHERS`,
`TLS_SHAPE_SUITES`, `TLS_SHAPE_GROUPS`, `TLS_SHAPE_MAXTLS` env, later config)
are honoured by the shim where mbedTLS supports the requested values:
cipher lists, TLS 1.3 suite lists, group lists and the 1.2/1.3 version caps
all map, unsupported names are logged and skipped. **No claim is made that
the resulting mbedTLS ClientHello passes Apple's GrandSlam fingerprint
grading** — the JA3/TLS-fingerprint shape of mbedTLS differs from
OpenSSL 1.1.1's (extension order, ALPN/compression behaviour, key-share
handling). If a station needs the OpenSSL shape, that is future work at the
record layer, not a config knob.

## Verification

Cross build (mipsel, `-ffreestanding -nostdlib -O2 -Wall`): all 109 mbedTLS
units, the shim, the entropy source and the modified tls.c compile with zero
warnings. `make -f rtos/player/Makefile all` links the full image with zero
unresolved TLS-layer symbols (the remaining inventory is the in-flight lwIP
bring-up's `hontoh_net_*` hooks, covered for link-testing only by a
/tmp-only stub object that is never committed). Final image: text 16.97 MB,
data 0.06 MB, bss 15.33 MB (≈32.4 MB total, region is 48 MiB); the TLS layer
adds ≈580 KB (mbedTLS 332 KB text + 56 KB rodata, shim 8 KB, bundle 184 KB).

Host test (`rtos/tests/tls_shim_host_test.c`, all passing, 3 consecutive
runs):

```
cc -O2 -Wall -Wextra -Wno-unused-parameter -Wno-comment \
   -I rtos/include -I rtos/src/net -I rtos/third_party/mbedtls/include \
   -o /tmp/tls_shim_host_test \
   rtos/tests/tls_shim_host_test.c rtos/src/net/openssl_mbedtls_shim.c \
   rtos/src/net/ca_bundle.c rtos/third_party/mbedtls/library/*.c -lpthread
/tmp/tls_shim_host_test
```

It replaces the MIPS entropy with /dev/urandom and drives `openssl s_server`
(CLI) through the real shim code paths: embedded bundle parse (121 certs),
file-based CA load, cipher/group/version mapping, strict TLS 1.3 **and**
1.2 handshakes with a full `SSL_write`/`SSL_read` round trip, hostname
mismatch rejected with `X509_V_ERR_HOSTNAME_MISMATCH`, strict rejection with
the right `X509_V_*` result against an empty store, the relaxed callback
clearing an untrusted-issuer error and completing the handshake with data
flowing, and EAGAIN on a blocking fd reporting `SSL_ERROR_SYSCALL` + EAGAIN.

Bugs the host test caught (and the fixes it motivated): the missing
`MBEDTLS_SHA384_C` (54 of 121 bundle certs unparseable), the NUL-terminator
requirement inside `mbedtls_x509_crt_parse`'s `buflen` for PEM, and the
`conf_ca_cb`/`conf_ca_chain` mutual-exclusion trap documented above.

## Future work

- **dtrng**: wire the X1600 digital TRNG into the entropy source (one file,
  see the security caveat).
- **OTA of the trust store**: the embedded bundle is firmware-fixed; the
  card path (`<card>/.local/cacert.pem`) already outranks it, and a settings
  UI could call `tls_set_card_root()`/rebuild paths without a reflash.
- **Session resumption**: mbedTLS client session tickets are parsed
  (TLS 1.3 NewSessionTickets are ignored gracefully today); caching sessions
  per host would shave one round trip off radio-list reconnects.
- **GrandSlam shape**: if fingerprint grading proves to matter, the record
  layer (not the shim's API) is where the OpenSSL-shape work would go.
