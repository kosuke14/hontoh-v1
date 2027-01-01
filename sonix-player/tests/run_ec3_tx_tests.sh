#!/bin/bash
# Focused host verification for the ec3 tx_template.c table trim.
#
# Builds the vendored transform code twice and compares:
#   trimmed : the sources as they are now (tables capped at 1024, no SR
#             codelets above, tx_float.o not built)
#   ref     : identical except tx_int32.c is compiled against the pre-trim
#             tx_template.c (kept in tests/.ec3ref/tx_template.c), so its
#             transform trees and tables are the untrimmed upstream ones
#
# Both variants run
#   - test_ec3_tx_mdct.c: av_tx_init + run for the lengths the decoder uses
#     (MDCT int32 inv 128/256, FFT 64/128) plus 512/1024 margin, checksummed
#   - test_ec3_decode_host.c: full decode of the AC-3/E-AC-3 fixtures,
#     PCM checksummed
# The checksum tables must match byte for byte. The trimmed build is also
# checked to refuse >1024 lengths and float transforms gracefully.
#
# Usage: tests/run_ec3_tx_tests.sh   (from anywhere; paths are resolved)
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
BUILD=tests/.ec3txbuild
REF=tests/.ec3ref
FF=src/system/decode/ec3/ffmpeg
# No -Wextra: upstream tx_template.c trips unused-parameter warnings that
# are not this test's concern (the main build uses plain -Wall too).
CFLAGS="-O2 -Wall -DHAVE_AV_CONFIG_H -DUSE_FIXED=1 \
	-I$FF -I$FF/libavutil -Isrc/system/decode/ec3"
LDLIBS="-lpthread -lm"

# EC3 sources, shared by both variants. tx_float.c is intentionally absent:
# the fixed decoder never requests float transforms.
EC3_SRCS="
	$FF/ac3.c $FF/ac3_parser.c $FF/ac3dec.c $FF/ac3dec_data.c $FF/ac3dsp.c
	$FF/ac3tab.c $FF/bswapdsp.c $FF/compat_impl.c $FF/crc.c $FF/eac3_data.c
	$FF/fixed_dsp.c $FF/float_dsp.c $FF/fmtconvert.c $FF/kbdwin.c $FF/lfg.c
	$FF/mathtables.c $FF/md5.c $FF/parser_stub.c $FF/reverse.c $FF/tx.c
	$FF/tx_int32.c $FF/tx_stub.c $FF/vlc.c
	src/system/decode/ec3/ec3dec.c
"

mkdir -p "$BUILD" "$REF"

# One-time: keep the untrimmed tx_template.c as the bit-exact reference. If
# tests/.ec3ref/tx_template.c already exists it is left alone, so the
# reference stays the true pre-trim file even as the sources move on.
if [ ! -f "$REF/tx_template.c" ]; then
	if [ -f /tmp/opencode/ec3tx/refdir/tx_template.c ]; then
		cp /tmp/opencode/ec3tx/refdir/tx_template.c "$REF/tx_template.c"
	else
		echo "run_ec3_tx_tests: $REF/tx_template.c missing and no snapshot at" \
			 "/tmp/opencode/ec3tx/refdir/tx_template.c; cannot build the" \
			 "untrimmed reference." >&2
		echo "Restore the original upstream file there and re-run." >&2
		exit 2
	fi
fi

compile() { # $1 = output, rest = sources
	gcc $CFLAGS -o "$1" "${@:2}" $LDLIBS || return 1
}

status=0

# --- variant builds -------------------------------------------------------
# trimmed: plain EC3_SRCS + the two test drivers
compile "$BUILD/tx_trimmed" tests/test_ec3_tx_mdct.c $EC3_SRCS || status=1
compile "$BUILD/decode_trimmed" tests/test_ec3_decode_host.c $EC3_SRCS || status=1

# ref: same list, but tx_int32.c comes from the reference directory, where
# the quoted `#include "tx_template.c"` resolves to the untrimmed file.
REF_SRCS="${EC3_SRCS//$FF\/tx_int32.c/$REF/tx_int32.c}"
cp "$FF/tx_int32.c" "$REF/tx_int32.c.new" && mv "$REF/tx_int32.c.new" "$REF/tx_int32.c"
compile "$BUILD/tx_ref" tests/test_ec3_tx_mdct.c $REF_SRCS || status=1
compile "$BUILD/decode_ref" tests/test_ec3_decode_host.c $REF_SRCS || status=1

[ "$status" -ne 0 ] && { echo "BUILD FAILED"; exit 1; }

# --- run and compare ------------------------------------------------------
"$BUILD/tx_ref" > "$BUILD/tx_ref.out"
"$BUILD/tx_trimmed" > "$BUILD/tx_trimmed.out"

echo "== transforms: untrimmed reference =="
cat "$BUILD/tx_ref.out"
echo "== transforms: trimmed =="
cat "$BUILD/tx_trimmed.out"

if diff -u "$BUILD/tx_ref.out" "$BUILD/tx_trimmed.out" > "$BUILD/tx.diff"; then
	echo "PASS: transform checksums identical (trimmed == untrimmed)"
else
	echo "FAIL: transform outputs differ:"
	cat "$BUILD/tx.diff"
	status=1
fi

# Beyond the cap the trimmed build must behave sanely: the float family is
# hard-refused (ENOSYS, it is not linked), and an oversized int32 MDCT must
# land on a graceful fallback or a clean error -- never a crash.
if EC3_TX_EXPECT_REFUSE=1 "$BUILD/tx_trimmed" > "$BUILD/refuse.out" 2>&1; then
	echo "PASS: beyond-cap and float requests handled gracefully"
else
	echo "FAIL: trimmed build did not handle beyond-cap/float requests cleanly"
	cat "$BUILD/refuse.out"
	status=1
fi

echo "== decode: untrimmed reference =="
"$BUILD/decode_ref" > "$BUILD/decode_ref.out"
cat "$BUILD/decode_ref.out"
echo "== decode: trimmed =="
"$BUILD/decode_trimmed" > "$BUILD/decode_trimmed.out"
cat "$BUILD/decode_trimmed.out"

if diff -u "$BUILD/decode_ref.out" "$BUILD/decode_trimmed.out" > "$BUILD/decode.diff"; then
	if grep -q "^done" "$BUILD/decode_trimmed.out"; then
		echo "PASS: AC-3/E-AC-3 decode bit-exact (trimmed == untrimmed)"
	else
		echo "FAIL: decode reported errors"
		status=1
	fi
else
	echo "FAIL: decoded PCM differs:"
	cat "$BUILD/decode.diff"
	status=1
fi

# --- BSS accounting -------------------------------------------------------
echo "== object sizes (target compiler, if present) =="
XCC=rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-gcc
XNM=rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-nm
if [ -x "$XCC" ]; then
	for src in "$FF/tx_int32.c" "$REF/tx_int32.c"; do
		obj="$BUILD/$(basename "$(dirname "$src")")_tx_int32.o"
		$XCC -O3 -march=mips32r2 -mno-madd4 -mplt -c $CFLAGS "$src" -o "$obj"
		# nm -S -t d: <value> <size> <type> <name>
		tabs=$($XNM -S -t d "$obj" | awk '$4 ~ /ff_tx_tab_/ { s += $2 } END { print s+0 }')
		text=$($XNM -S -t d "$obj" | awk '$3 ~ /^[Tt]$/ { s += $2 } END { print s+0 }')
		echo "$(basename "$src") [$(basename "$obj")]: twiddle tables = $tabs bytes, code = $text bytes"
	done
else
	echo "(cross toolchain not found, skipping object size report)"
fi

exit $status
