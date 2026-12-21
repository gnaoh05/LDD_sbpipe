#!/usr/bin/env bash
set -uo pipefail

FAIL=0
DMESG_LOG="dmesg-test.log"

check() {
    local name="$1"
    shift
    if "$@"; then
        echo "$name: PASS"
    else
        echo "$name: FAIL"
        FAIL=1
    fi
}

if (( $(nproc) < 2 )); then
    echo "ERROR: nproc=$(nproc) < 2 (de bai cam test tren 1 CPU)"
    exit 1
fi

rmmod sbpipe 2>/dev/null || true
DMESG_START=$(dmesg | wc -l)

echo "=== Module initialization ==="
insmod ./sbpipe.ko || exit 1
sleep 0.2
check "Device creation" test -c /dev/sbpipe0 -a -c /dev/sbpipe1
check "Default capacity" test "$(cat /sys/module/sbpipe/parameters/capacity)" = "4096"
rmmod sbpipe || exit 1
check "Device removal" test ! -e /dev/sbpipe0 -a ! -e /dev/sbpipe1

insmod ./sbpipe.ko capacity=128 || exit 1
sleep 0.2
check "Custom capacity" test "$(cat /sys/module/sbpipe/parameters/capacity)" = "128"

echo ""
echo "=== Test basic ==="
check "Test basic" ./tests/test_basic

echo ""
echo "=== Test blocking ==="
check "Test blocking" ./tests/test_blocking

echo ""
echo "=== Test nonblock ==="
check "Test nonblock" ./tests/test_nonblock

echo ""
echo "=== Test poll ==="
check "Test poll" ./tests/test_poll

echo ""
echo "=== Test stress ==="
check "Test stress" ./tests/test_stress 60

echo ""
echo "=== Module in use ==="
exec 3<>/dev/sbpipe0
if rmmod sbpipe; then
    echo "Module protection: FAIL"
    FAIL=1
else
    echo "Module protection: PASS"
fi
exec 3>&- 3<&-

echo ""
echo "=== Module cleanup ==="
if rmmod sbpipe && [[ ! -d /sys/module/sbpipe && ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 ]]; then
    echo "Module cleanup: PASS"
else
    echo "Module cleanup: FAIL"
    FAIL=1
fi

echo ""
echo "=== Kernel log check ==="
dmesg | tail -n +"$((DMESG_START + 1))" > "$DMESG_LOG"
if grep -iE 'oops|BUG:|WARNING:|Call Trace:|kernel panic|scheduling while atomic|Unable to handle kernel|possible.*deadlock|task .* blocked' "$DMESG_LOG"; then
    echo "Kernel log: FAIL"
    FAIL=1
else
    echo "Kernel log: PASS"
fi

echo ""
if (( FAIL == 0 )); then
    echo "=== ALL TESTS PASSED ==="
else
    echo "=== SOME TESTS FAILED ==="
fi
exit "$FAIL"
