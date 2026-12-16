#!/usr/bin/env bash
set -uo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FAULT_DIR="$ROOT_DIR/fault_injection"
TEST_DIR="$ROOT_DIR/tests"
LOG_DIR="$ROOT_DIR/logs"

if [[ $EUID -ne 0 ]]; then
    echo "Error: Please run with sudo: sudo $0"
    exit 1
fi

mkdir -p "$LOG_DIR"
FAULT_LOG="$LOG_DIR/fault_injection.log"
exec > >(tee "$FAULT_LOG") 2>&1

echo "=== Fault Injection Test (sbpipe_buggy without mutex lock) ==="
make -C "$FAULT_DIR" CC=x86_64-linux-gnu-gcc || exit 1
make -C "$TEST_DIR" CC=x86_64-linux-gnu-gcc || exit 1

if lsmod | grep -q '^sbpipe\b'; then
    rmmod sbpipe || exit 1
fi
if lsmod | grep -q '^sbpipe_buggy\b'; then
    rmmod sbpipe_buggy || exit 1
fi

cleanup() {
    if lsmod | grep -q '^sbpipe_buggy\b'; then
        rmmod sbpipe_buggy >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

insmod "$FAULT_DIR/sbpipe_buggy.ko" || exit 1
sleep 0.2

FAILED=0
echo "--- Running functional tests against sbpipe_buggy ---"
if ! "$TEST_DIR/test_functional"; then
    echo "[DETECTED] test_functional failed on sbpipe_buggy as expected!"
    FAILED=1
fi

echo "--- Running 5s stress test against sbpipe_buggy ---"
if ! timeout 20 "$TEST_DIR/test_stress" 5; then
    echo "[DETECTED] test_stress failed/timed out on sbpipe_buggy as expected!"
    FAILED=1
fi

if [[ $FAILED -eq 1 ]]; then
    if [[ -n "${SUDO_USER:-}" ]]; then
        chown -R "$SUDO_USER:$SUDO_USER" "$LOG_DIR"
    fi
    echo ""
    echo "=== SUCCESS: Test suite caught the missing-lock concurrency bug ==="
    exit 0
else
    echo ""
    echo "=== UNEXPECTED: Test suite did not detect a failure ==="
    exit 1
fi
