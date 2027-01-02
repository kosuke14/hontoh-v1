#!/usr/bin/env python3
"""Generate rtos/src/net/ca_bundle.c from the packer's CA bundle.

The bare-metal image has no rootfs, so the trust anchors that HTTPS
verification needs travel inside it: sonix-packer's image ships
/etc/ssl/cert.pem (Mozilla bundle, as used by the Linux rootfs), and this
script turns that file into a const byte array with an accessor
`const unsigned char *hontoh_ca_bundle(size_t *len)` that
openssl_mbedtls_shim.c's SSL_CTX_load_embedded_ca() hands to
mbedtls_x509_crt_parse().

Run after refreshing the packer asset:

    python3 rtos/src/net/gen_ca_bundle.py

The output is committed: the player build never runs this script (the
image must reproduce from what is checked in).
"""

import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SRC = REPO / "sonix-packer" / "assets" / "V1" / "etc" / "ssl" / "cert.pem"
OUT = REPO / "rtos" / "src" / "net" / "ca_bundle.c"

HEADER = """\
/*
 * Hontoh RTOS - embedded CA trust anchors (GENERATED FILE, do not edit).
 *
 * Regenerate with rtos/src/net/gen_ca_bundle.py from
 * sonix-packer/assets/V1/etc/ssl/cert.pem (Mozilla CA bundle, the same
 * file the Linux rootfs installs at /etc/ssl/cert.pem).  Committed so the
 * build is reproducible from the tree alone.
 *
 * NUL-terminated so PEM parsing can scan it without a copy.
 */
#include <stddef.h>

"""

FOOTER = """
const unsigned char *hontoh_ca_bundle(size_t *len)
{
\tif (len)
\t\t*len = (size_t)sizeof(g_hontoh_ca_bundle) - 1; /* exclude the NUL */
\treturn g_hontoh_ca_bundle;
}
"""


def main() -> int:
    data = SRC.read_bytes()
    certs = data.count(b"-----BEGIN CERTIFICATE-----")
    if certs == 0:
        print(f"error: {SRC} contains no certificates", file=sys.stderr)
        return 1

    parts = [HEADER, "static const unsigned char g_hontoh_ca_bundle[] = {\n"]
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        parts.append("    " + " ".join(f"0x{b:02X}," for b in chunk) + "\n")
    parts.append("    0x00,  /* NUL terminator, not counted in the length */\n")
    parts.append("};\n")
    parts.append(FOOTER)
    OUT.write_text("".join(parts))

    print(
        f"wrote {OUT.relative_to(REPO)}: {len(data)} bytes, {certs} certificates"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
