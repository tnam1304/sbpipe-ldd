#!/bin/sh
set -u
STRESS_SEC="${1:-60}"
MOD_PATH="${2:-/root/sbpipe.ko}"
RC=0

echo "=== Platform Info ==="
uname -a
echo "CPUs: $(nproc)"

dmesg -c > /dev/null 2>&1 || true

echo "=== Loading module: $MOD_PATH ==="
insmod "$MOD_PATH" || { echo "[FAIL] insmod failed"; exit 1; }
sleep 1
ls -l /dev/sbpipe0 /dev/sbpipe1 || { echo "[FAIL] device nodes missing"; rmmod sbpipe; exit 1; }

echo "=== Running C Test Suite ==="
/root/test_sbpipe "$STRESS_SEC"
TEST_RC=$?
[ "$TEST_RC" -ne 0 ] && RC=1

echo "=== TC11: rmmod rejected while open ==="
exec 3<>/dev/sbpipe0
rmmod sbpipe 2>/dev/null || true
if lsmod | grep -q "^sbpipe "; then
    echo "[PASS] TC11: rmmod correctly rejected while open"
else
    echo "[FAIL] TC11: rmmod succeeded while device was open!"
    RC=1
fi
exec 3>&-

echo "=== Unloading module ==="
if rmmod sbpipe; then
    echo "[PASS] TC12: rmmod succeeded cleanly after close"
else
    echo "[FAIL] TC12: rmmod failed after close"
    RC=1
fi

echo "=== Checking dmesg ==="
DMESG_OUT=$(dmesg)
echo "$DMESG_OUT"
if echo "$DMESG_OUT" | grep -Eqi "oops|BUG:|WARNING:|Call Trace:|lockdep|sleeping function called from invalid context"; then
    echo "[FAIL] Kernel warning/oops/BUG detected in dmesg!"
    RC=1
else
    echo "[PASS] dmesg clean (no oops/BUG/WARNING)"
fi

echo "=== Final Exit Code: $RC ==="
exit "$RC"
