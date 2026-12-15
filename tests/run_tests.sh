#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
DRV_DIR="$ROOT_DIR/driver"
TEST_DIR="$ROOT_DIR/tests"
LOG_DIR="$ROOT_DIR/logs"
STRESS_SEC="${1:-60}"

mkdir -p "$LOG_DIR"
TEST_LOG="$LOG_DIR/final_test_run.log"
DMESG_LOG="$LOG_DIR/final_dmesg.log"

exec > >(tee "$TEST_LOG") 2>&1

echo "============================================================"
echo " sbpipe Automated Verification Suite"
echo " Kernel: $(uname -r) | Arch: $(uname -m) | CPUs: $(nproc)"
echo " Date:   $(date -Iseconds)"
echo "============================================================"

# Build driver and test binaries
echo "[BUILD] Compiling sbpipe.ko and user-space test programs..."
make -C "$DRV_DIR" clean >/dev/null
make -C "$DRV_DIR"
gcc -O2 -Wall -Wextra -pthread -o "$TEST_DIR/test_sbpipe" "$TEST_DIR/test_sbpipe.c"
gcc -O2 -Wall -Wextra -pthread -o "$TEST_DIR/stress_sbpipe" "$TEST_DIR/stress_sbpipe.c"

# Ensure module is not loaded before starting
sudo rmmod sbpipe 2>/dev/null || true

# Clear dmesg baseline mark
DMESG_BEFORE="$(sudo dmesg | wc -l)"

# TC-01: Load module, verify auto nodes, dynamic major, default capacity=4096
echo "[TC-01] Loading sbpipe.ko with default capacity..."
sudo insmod "$DRV_DIR/sbpipe.ko"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
CAP_VAL="$(cat /sys/module/sbpipe/parameters/capacity)"
if [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 && "$CAP_VAL" == "4096" ]]; then
    echo "[PASS] TC-01: /dev/sbpipe0, /dev/sbpipe1 created automatically, capacity=$CAP_VAL"
else
    echo "[FAIL] TC-01: device nodes or capacity mismatch"
    exit 1
fi

# TC-02..TC-13: Functional test suite
"$TEST_DIR/test_sbpipe" 4096

# TC-15: Stress test 4W/4R for STRESS_SEC seconds
"$TEST_DIR/stress_sbpipe" /dev/sbpipe0 "$STRESS_SEC"

# TC-14: rmmod refused while open, clean removal after close
echo "[TC-14] Testing rmmod refusal while open and clean unload after close..."
exec 3> /dev/sbpipe0
if sudo rmmod sbpipe 2>/dev/null; then
    echo "[FAIL] TC-14: rmmod succeeded while fd was still open!"
    exit 1
fi
exec 3>&-
sudo rmmod sbpipe
if [[ ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 ]] && ! grep -q " sbpipe$" /proc/devices; then
    echo "[PASS] TC-14: rmmod refused while open; clean unload left no /dev or /proc/devices entries"
else
    echo "[FAIL] TC-14: leftover resources after rmmod"
    exit 1
fi

# TC-01b: Verify custom capacity module parameter (capacity=256)
echo "[TC-01b] Testing custom module parameter capacity=256..."
sudo insmod "$DRV_DIR/sbpipe.ko" capacity=256
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
CAP_CUSTOM="$(cat /sys/module/sbpipe/parameters/capacity)"
"$TEST_DIR/test_sbpipe" 256
sudo rmmod sbpipe
echo "[PASS] TC-01b: Custom capacity=$CAP_CUSTOM verified cleanly"

# TC-16: Check dmesg for any Oops, BUG, WARNING, Call Trace during entire run
sudo dmesg | tail -n +"$((DMESG_BEFORE + 1))" > "$DMESG_LOG"
echo "=== Kernel dmesg during test run ==="
cat "$DMESG_LOG"
if grep -Eqi "(Oops:|BUG:|WARNING:|Call Trace:|KASAN:)" "$DMESG_LOG"; then
    echo "[FAIL] TC-16: Kernel error/warning detected in dmesg!"
    exit 1
else
    echo "[PASS] TC-16: Zero Oops/BUG/WARNING in dmesg throughout entire test suite"
fi

echo "============================================================"
echo " ALL TESTS PASSED (exit code 0)"
echo " Logs saved to: $TEST_LOG and $DMESG_LOG"
echo "============================================================"
