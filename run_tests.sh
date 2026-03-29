#!/bin/bash
# Full test pipeline: create NTFS images, boot ReactOS with each one,
# and parse test results from serial output.
#
# NOTE ON AUTO-RUN:
# The ReactOS LiveCD does not automatically run programs from a secondary
# disk. To make ntfs_test.exe run automatically, one would need to either:
#   - Modify the LiveCD ISO to include a startup script/registry entry
#   - Use an unattend.inf that launches the test exe
#   - Inject a RunOnce registry key via the hive
# For now, use --manual mode which launches QEMU with a GUI so you can
# open a command prompt and run D:\ntfs_test.exe (or whichever drive letter
# ReactOS assigns to the secondary disk).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

usage() {
    cat <<'USAGE'
Usage: run_tests.sh [OPTIONS] [reactos-iso]

If no ISO is given, searches for livecd.iso or bootcd.iso in the default
ReactOS build directory.

Options:
  --manual            Launch QEMU with GUI for manual test execution
  --timeout SECONDS   Per-test QEMU timeout (default: 120)
  --images-dir DIR    Directory for test images (default: test_images)
  --results-dir DIR   Directory for results (default: test_results)
  --skip-create       Skip image creation (reuse existing images)
  -h, --help          Show this help
USAGE
    exit "${1:-0}"
}

# Defaults
MANUAL=0
TIMEOUT=120
IMAGES_DIR="${SCRIPT_DIR}/test_images"
RESULTS_DIR="${SCRIPT_DIR}/test_results"
SKIP_CREATE=0
ISO=""

# Parse arguments
while [ $# -gt 0 ]; do
    case "$1" in
        --manual)       MANUAL=1; shift ;;
        --timeout)      TIMEOUT="$2"; shift 2 ;;
        --images-dir)   IMAGES_DIR="$2"; shift 2 ;;
        --results-dir)  RESULTS_DIR="$2"; shift 2 ;;
        --skip-create)  SKIP_CREATE=1; shift ;;
        -h|--help)      usage 0 ;;
        -*)             echo "Unknown option: $1" >&2; usage 1 ;;
        *)
            if [ -z "$ISO" ]; then
                ISO="$1"
            else
                echo "Unexpected argument: $1" >&2
                usage 1
            fi
            shift
            ;;
    esac
done

# Auto-detect ISO if not specified
if [ -z "$ISO" ]; then
    REACTOS_BUILD="${SCRIPT_DIR}/../reactos/build"
    # Prefer livecd over bootcd since it boots to a usable desktop
    if [ -f "${REACTOS_BUILD}/livecd.iso" ]; then
        ISO="${REACTOS_BUILD}/livecd.iso"
        echo "Auto-detected LiveCD: $ISO"
    elif [ -f "${REACTOS_BUILD}/bootcd.iso" ]; then
        ISO="${REACTOS_BUILD}/bootcd.iso"
        echo "Auto-detected BootCD: $ISO"
        echo "WARNING: bootcd.iso requires installation; livecd.iso is recommended."
        echo "  Build it with: cmake --build /path/to/reactos/build --target livecd"
    else
        echo "ERROR: No ReactOS ISO found. Provide one as an argument or build livecd:"
        echo "  cd /path/to/reactos/build && cmake --build . --target livecd"
        exit 1
    fi
fi

if [ ! -f "$ISO" ]; then
    echo "ERROR: ISO not found: $ISO" >&2
    exit 1
fi

mkdir -p "$RESULTS_DIR"

# Step 1: Create test images
if [ "$SKIP_CREATE" -eq 0 ]; then
    echo "=== Step 1: Creating test NTFS images ==="
    "${SCRIPT_DIR}/create_images.sh" "$IMAGES_DIR"
else
    echo "=== Step 1: Skipping image creation (--skip-create) ==="
    if [ ! -d "$IMAGES_DIR" ] || [ -z "$(ls -A "$IMAGES_DIR"/*.img 2>/dev/null)" ]; then
        echo "ERROR: No images found in $IMAGES_DIR. Run without --skip-create first."
        exit 1
    fi
fi

echo ""
echo "=== Step 2: Running tests ==="

total_suites=0
passed_suites=0
failed_suites=0
timeout_suites=0

for img in "$IMAGES_DIR"/*.img; do
    name=$(basename "$img" .img)
    serial_log="${RESULTS_DIR}/${name}_serial.log"
    total_suites=$((total_suites + 1))

    echo ""
    echo "--- Test suite: $name ---"

    # Build QEMU flags
    QEMU_FLAGS=(--test-image "$img" --serial-log "$serial_log" --timeout "$TIMEOUT")
    if [ "$MANUAL" -eq 1 ]; then
        QEMU_FLAGS+=(--gui)
        echo "MANUAL MODE: QEMU will open with a GUI."
        echo "  1. Wait for ReactOS to boot to the desktop"
        echo "  2. Open a Command Prompt"
        echo "  3. Run: D:\\ntfs_test.exe  (drive letter may vary, check E: F: etc.)"
        echo "  4. Close QEMU when done, or wait for timeout"
    fi

    "${SCRIPT_DIR}/run_qemu.sh" "${QEMU_FLAGS[@]}" "$ISO"

    # Parse results from serial log
    echo ""
    echo "  Results for $name:"

    if [ ! -s "$serial_log" ]; then
        echo "  [TIMEOUT/NO OUTPUT] No serial output captured."
        timeout_suites=$((timeout_suites + 1))
        continue
    fi

    # Show all PASS/FAIL lines
    if grep -q "^PASS\|^FAIL" "$serial_log" 2>/dev/null; then
        grep "^PASS\|^FAIL" "$serial_log" | sed 's/^/  /'
    fi

    # Check for TEST_DONE summary line: TEST_DONE <run> <passed> <failed>
    if grep -q "^TEST_DONE" "$serial_log" 2>/dev/null; then
        done_line=$(grep "^TEST_DONE" "$serial_log" | tail -1)
        run=$(echo "$done_line" | awk '{print $2}')
        pass=$(echo "$done_line" | awk '{print $3}')
        fail=$(echo "$done_line" | awk '{print $4}')
        echo "  Summary: $run tests, $pass passed, $fail failed"

        if [ "$fail" -eq 0 ] && [ "$run" -gt 0 ]; then
            passed_suites=$((passed_suites + 1))
        else
            failed_suites=$((failed_suites + 1))
        fi
    elif grep -q "^TEST_START" "$serial_log" 2>/dev/null; then
        echo "  [INCOMPLETE] TEST_START seen but no TEST_DONE -- possible crash or timeout."
        timeout_suites=$((timeout_suites + 1))
    else
        echo "  [NO TEST OUTPUT] Serial log exists but no test markers found."
        echo "  This is expected if the test exe was not run (see --manual mode)."
        timeout_suites=$((timeout_suites + 1))
    fi
done

# Final summary
echo ""
echo "============================================"
echo "  FINAL SUMMARY"
echo "============================================"
echo "  Total test suites:  $total_suites"
echo "  Passed:             $passed_suites"
echo "  Failed:             $failed_suites"
echo "  Timeout/No output:  $timeout_suites"
echo "============================================"

if [ "$passed_suites" -eq "$total_suites" ] && [ "$total_suites" -gt 0 ]; then
    echo "  ALL SUITES PASSED"
    exit 0
elif [ "$MANUAL" -eq 1 ] && [ "$timeout_suites" -eq "$total_suites" ]; then
    # In manual mode, no output is expected if user didn't run the exe
    echo "  No automated results (manual mode). Check serial logs in $RESULTS_DIR/"
    exit 0
else
    echo "  SOME SUITES FAILED OR TIMED OUT"
    exit 1
fi
