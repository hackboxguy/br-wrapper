#!/bin/sh
# Host tests of fpd-hid-bridge's control channel: builds the bridge twice (normal, and with
# ThreadSanitizer) plus the openlog shim, and runs tests/test_control.py against each binary.
#   tests/run.sh [unittest args]       e.g. tests/run.sh -k Channel2
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(dirname "$HERE")
OUT=${FPD_TEST_BUILD:-$(mktemp -d /tmp/fpd-bridge-tests.XXXXXX)}
CC=${CC:-cc}

$CC -shared -fPIC -O2 -Wall -o "$OUT/openlog.so" "$HERE/openlog.c" -ldl
for v in plain tsan; do
	flags="-O2 -g -Werror"
	[ $v = tsan ] && flags="-O1 -g -Werror -fsanitize=thread"
	cmake -S "$SRC" -B "$OUT/$v" -DCMAKE_C_FLAGS="$flags" -DCMAKE_EXE_LINKER_FLAGS="$( [ $v = tsan ] && echo -fsanitize=thread)" >/dev/null
	cmake --build "$OUT/$v" >/dev/null
done

rc=0
for v in plain tsan; do
	echo "=== $v build"
	# TSan: any report fails the run (halt_on_error=1 makes the bridge exit 66)
	BRIDGE="$OUT/$v/fpd-hid-bridge" OPENLOG_SHIM="$OUT/openlog.so" \
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" \
		python3 -m unittest discover -s "$HERE" -p 'test_*.py' "$@" || rc=1
done
exit $rc
