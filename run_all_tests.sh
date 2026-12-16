#!/usr/bin/env bash
set -uo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DRIVER_DIR="$ROOT_DIR/driver"
TEST_DIR="$ROOT_DIR/tests"
LOG_DIR="$ROOT_DIR/logs"

STRESS_SECS="${STRESS_SECS:-65}"

if [[ $EUID -ne 0 ]]; then
    echo "Error: Please run this script with sudo (needed for insmod/rmmod/dmesg):"
    echo "  sudo $0"
    exit 1
fi

mkdir -p "$LOG_DIR"
STAMP="$(date +%Y%m%d_%H%M%S)"
RUN_LOG="$LOG_DIR/test_run_${STAMP}.log"
DMESG_LOG="$LOG_DIR/dmesg_${STAMP}.log"
LATEST_RUN="$LOG_DIR/latest_test.log"
LATEST_DMESG="$LOG_DIR/latest_dmesg.log"

exec > >(tee "$RUN_LOG") 2>&1

echo "=== sbpipe Full Verification Suite ==="
echo "Date      : $(date -Is)"
echo "Kernel    : $(uname -r)"
echo "CPUs      : $(nproc)"
echo "Stress    : ${STRESS_SECS}s"
echo ""

# 1. Build driver and tests
echo "[1/6] Building driver and test binaries..."
make -C "$DRIVER_DIR" CC=x86_64-linux-gnu-gcc || exit 1
make -C "$TEST_DIR" CC=x86_64-linux-gnu-gcc || exit 1

# Ensure clean module state
if lsmod | grep -q '^sbpipe\b'; then
    rmmod sbpipe || { echo "Failed to unload pre-existing sbpipe"; exit 1; }
fi

# Capture dmesg baseline line count
DMESG_BEFORE_LINES=$(dmesg | wc -l)

cleanup() {
    if lsmod | grep -q '^sbpipe\b'; then
        rmmod sbpipe >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

# 2. Load module (default capacity=4096)
echo "[2/6] Loading sbpipe.ko..."
insmod "$DRIVER_DIR/sbpipe.ko" || exit 1
sleep 0.2
ls -l /dev/sbpipe0 /dev/sbpipe1 || exit 1

# 3. Run TC01-TC11 functional tests
echo "[3/6] Running functional test suite (TC01-TC11)..."
"$TEST_DIR/test_functional"
FUNC_RC=$?
if [[ $FUNC_RC -ne 0 ]]; then
    echo "[FAIL] Functional tests failed (rc=$FUNC_RC)"
    exit 1
fi

# 4. Run TC13 stress test (4 writers, 4 readers, >= 60s)
echo "[4/6] Running multi-threaded stress test (TC13)..."
"$TEST_DIR/test_stress" "$STRESS_SECS"
STRESS_RC=$?
if [[ $STRESS_RC -ne 0 ]]; then
    echo "[FAIL] Stress test failed (rc=$STRESS_RC)"
    exit 1
fi

# 5. Run TC12: rmmod while open must fail; rmmod after close must succeed cleanly
echo "[5/6] Running TC12: rmmod refusal while open & clean unload..."
exec 3<>/dev/sbpipe0
if rmmod sbpipe 2>/dev/null; then
    echo "  [FAIL] TC12: rmmod succeeded while /dev/sbpipe0 was still open!"
    exec 3>&-
    exit 1
else
    echo "  [OK] rmmod refused while /dev/sbpipe0 is open"
fi
exec 3>&-

rmmod sbpipe || { echo "  [FAIL] TC12: rmmod failed after closing all fds"; exit 1; }
if [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]] || lsmod | grep -q '^sbpipe\b'; then
    echo "  [FAIL] TC12: leftover device nodes or module entry after rmmod"
    exit 1
fi
echo "  [PASS] TC12"

# 6. Inspect dmesg delta for oops, BUG, WARNING
echo "[6/6] Checking dmesg for Oops, BUG, or WARNING..."
dmesg | tail -n +"$((DMESG_BEFORE_LINES + 1))" > "$DMESG_LOG"
cat "$DMESG_LOG"

if grep -E -i 'oops|BUG:|WARNING:|Call Trace:|general protection|unable to handle kernel' "$DMESG_LOG"; then
    echo "[FAIL] Kernel warning/BUG/oops detected in dmesg!"
    cp "$RUN_LOG" "$LATEST_RUN"
    cp "$DMESG_LOG" "$LATEST_DMESG"
    exit 1
fi

cp "$RUN_LOG" "$LATEST_RUN"
cp "$DMESG_LOG" "$LATEST_DMESG"

if [[ -n "${SUDO_USER:-}" ]]; then
    chown -R "$SUDO_USER:$SUDO_USER" "$LOG_DIR"
fi

echo ""
echo "=== ALL TESTS PASSED (EXIT 0) ==="
echo "Logs saved:"
echo "  $RUN_LOG"
echo "  $DMESG_LOG"
exit 0
