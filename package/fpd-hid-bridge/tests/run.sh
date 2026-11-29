#!/bin/sh
# Host tests of fpd-hid-bridge: builds the bridge three times (normal, ThreadSanitizer, and
# AddressSanitizer + UndefinedBehaviorSanitizer) plus the openlog shim, and runs every
# tests/test_*.py against each binary. Any sanitizer report fails the run.
#   tests/run.sh [unittest args]       e.g. tests/run.sh -k Channel2
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(dirname "$HERE")
OUT=${FPD_TEST_BUILD:-$(mktemp -d /tmp/fpd-bridge-tests.XXXXXX)}
CC=${CC:-cc}

$CC -shared -fPIC -O2 -Wall -o "$OUT/openlog.so" "$HERE/openlog.c" -ldl
for v in plain tsan asan; do
	flags="-O2 -g -Werror" ldflags=
	case $v in
	tsan) flags="-O1 -g -Werror -fsanitize=thread" ldflags=-fsanitize=thread ;;
	asan)
		flags="-O1 -g -Werror -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
		ldflags="-fsanitize=address,undefined"
		;;
	esac
	cmake -S "$SRC" -B "$OUT/$v" -DCMAKE_C_FLAGS="$flags" -DCMAKE_EXE_LINKER_FLAGS="$ldflags" >/dev/null
	cmake --build "$OUT/$v" >/dev/null
done

rc=0
for v in plain tsan asan; do
	echo "=== $v build"
	# Any sanitizer report fails the run: the bridge exits 66. ASan must not insist on being
	# first in the preload list (the openlog shim is LD_PRELOADed).
	BRIDGE="$OUT/$v/fpd-hid-bridge" OPENLOG_SHIM="$OUT/openlog.so" \
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" \
	ASAN_OPTIONS="exitcode=66 verify_asan_link_order=0 detect_leaks=0" \
	UBSAN_OPTIONS="halt_on_error=1 exitcode=66 print_stacktrace=1" \
		python3 -m unittest discover -s "$HERE" -p 'test_*.py' "$@" || rc=1
done
exit $rc
