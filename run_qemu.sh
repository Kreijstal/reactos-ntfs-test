#!/bin/bash
# Boot ReactOS in QEMU with an optional NTFS test image as secondary disk.
# Serial output is captured to a log file for automated result parsing.
set -euo pipefail

usage() {
    cat <<'USAGE'
Usage: run_qemu.sh [OPTIONS] <reactos-iso>

Options:
  --test-image PATH   Attach an NTFS test image as secondary IDE disk
  --serial-log PATH   Serial output file (default: serial.log)
  --timeout SECONDS   Kill QEMU after this many seconds (default: 120)
  --gui               Use GTK display instead of headless mode
  --memory SIZE       VM memory (default: 512M)
  -h, --help          Show this help

Examples:
  ./run_qemu.sh bootcd.iso
  ./run_qemu.sh --gui --test-image test_images/basic_read.img livecd.iso
  ./run_qemu.sh --timeout 300 --serial-log out.log livecd.iso
USAGE
    exit "${1:-0}"
}

# Defaults
TEST_IMG=""
SERIAL_LOG="serial.log"
TIMEOUT=120
DISPLAY_OPT="-display none"
MEMORY="512M"
ISO=""

# Parse arguments
while [ $# -gt 0 ]; do
    case "$1" in
        --test-image)  TEST_IMG="$2"; shift 2 ;;
        --serial-log)  SERIAL_LOG="$2"; shift 2 ;;
        --timeout)     TIMEOUT="$2"; shift 2 ;;
        --gui)         DISPLAY_OPT="-display none"; shift ;;
        --memory)      MEMORY="$2"; shift 2 ;;
        -h|--help)     usage 0 ;;
        -*)            echo "Unknown option: $1" >&2; usage 1 ;;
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

if [ -z "$ISO" ]; then
    echo "ERROR: No ReactOS ISO specified." >&2
    usage 1
fi

if [ ! -f "$ISO" ]; then
    echo "ERROR: ISO not found: $ISO" >&2
    exit 1
fi

# Build QEMU command
QEMU_ARGS=(
    -m "$MEMORY"
    -cdrom "$ISO"
    -boot d
    -serial "file:${SERIAL_LOG}"
    -no-reboot
    $DISPLAY_OPT
)

if [ -n "$TEST_IMG" ]; then
    if [ ! -f "$TEST_IMG" ]; then
        echo "ERROR: Test image not found: $TEST_IMG" >&2
        exit 1
    fi
    QEMU_ARGS+=(-drive "file=${TEST_IMG},format=raw,if=ide,index=1,media=disk")
    echo "Attached test image: $TEST_IMG"
fi

echo "Booting ReactOS from: $ISO"
echo "Serial output: $SERIAL_LOG"
echo "Timeout: ${TIMEOUT}s"
echo "Display: $DISPLAY_OPT"

# Clear previous serial log
> "$SERIAL_LOG"

# Run QEMU with timeout
if timeout "${TIMEOUT}s" qemu-system-x86_64 "${QEMU_ARGS[@]}"; then
    echo "QEMU exited normally."
else
    exit_code=$?
    if [ $exit_code -eq 124 ]; then
        echo "QEMU killed after ${TIMEOUT}s timeout."
    else
        echo "QEMU exited with code $exit_code."
    fi
fi

echo "Serial log saved to: $SERIAL_LOG"
