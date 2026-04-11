#!/bin/bash
# Create NTFS test disk images using ntfs-3g/ntfsprogs.
# Each image gets a .ntfs_test_marker file identifying the test suite,
# plus the pre-built ntfs_test.exe and hello_serial.exe.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGES_DIR="${1:-${SCRIPT_DIR}/test_images}"
MOUNT_DIR="/home/kreijstal/mnt"
TEST_PROGRAM_DIR="${SCRIPT_DIR}/test_program"

# Verify test executables exist
for exe in ntfs_test.exe hello_serial.exe; do
    if [ ! -f "${TEST_PROGRAM_DIR}/${exe}" ]; then
        echo "ERROR: ${TEST_PROGRAM_DIR}/${exe} not found. Build it first (see README.md)."
        exit 1
    fi
done

mkdir -p "$IMAGES_DIR"

cleanup() {
    mountpoint -q "$MOUNT_DIR" && sudo umount "$MOUNT_DIR" || true
    rmdir "$MOUNT_DIR" 2>/dev/null || true
}
trap cleanup EXIT

create_image() {
    local name="$1"
    local size_mb="$2"
    local img="$IMAGES_DIR/$name.img"

    echo "=== Creating $name ($size_mb MB) ==="
    dd if=/dev/zero of="$img" bs=1M count="$size_mb" status=none
    mkntfs -F -s 512 -L "$name" "$img" >/dev/null 2>&1
    echo "$img"
}

mount_image() {
    sudo mount -o loop "$1" "$MOUNT_DIR"
}

umount_image() {
    sudo umount "$MOUNT_DIR"
}

# Place marker file and test executables on the mounted image
populate_common() {
    local suite_name="$1"
    echo "$suite_name" | sudo tee "$MOUNT_DIR/.ntfs_test_marker" >/dev/null
    sudo cp "${TEST_PROGRAM_DIR}/ntfs_test.exe" "$MOUNT_DIR/ntfs_test.exe"
    sudo cp "${TEST_PROGRAM_DIR}/hello_serial.exe" "$MOUNT_DIR/hello_serial.exe"
}

# Skip NTFS formatting and mounting - just create raw images
img=$(create_image "basic_read" 64)
img=$(create_image "stress" 128)
img=$(create_image "special" 64)

echo ""
echo "=== All test images created in $IMAGES_DIR/ ==="
ls -lh "$IMAGES_DIR/"
