#!/bin/bash
# Create NTFS test disk images using ntfs-3g/ntfsprogs.
# Each image gets a .ntfs_test_marker file identifying the test suite,
# plus the pre-built ntfs_test.exe and hello_serial.exe.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGES_DIR="${1:-${SCRIPT_DIR}/test_images}"
MOUNT_DIR=$(mktemp -d)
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

# --- Test 1: basic_read ---
# Contains hello.txt, subdir/nested.txt, random.bin with md5
img=$(create_image "basic_read" 64)
mount_image "$img"
populate_common "basic_read"
echo "Hello from NTFS!" | sudo tee "$MOUNT_DIR/hello.txt" >/dev/null
sudo mkdir -p "$MOUNT_DIR/subdir"
echo "Nested file content" | sudo tee "$MOUNT_DIR/subdir/nested.txt" >/dev/null
sudo dd if=/dev/urandom of="$MOUNT_DIR/random.bin" bs=1K count=64 status=none
sudo md5sum "$MOUNT_DIR/random.bin" | cut -d' ' -f1 | sudo tee "$MOUNT_DIR/random.bin.md5" >/dev/null
umount_image

# --- Test 2: stress ---
# 100 small files in many/, 1 large file (10 MB)
img=$(create_image "stress" 128)
mount_image "$img"
populate_common "stress"
sudo dd if=/dev/urandom of="$MOUNT_DIR/large.bin" bs=1M count=10 status=none
sudo md5sum "$MOUNT_DIR/large.bin" | cut -d' ' -f1 | sudo tee "$MOUNT_DIR/large.bin.md5" >/dev/null
sudo mkdir -p "$MOUNT_DIR/many"
for i in $(seq 1 100); do
    echo "file number $i" | sudo tee "$MOUNT_DIR/many/file_$i.txt" >/dev/null
done
umount_image

# --- Test 3: special ---
# Spaces in filenames, long filenames, deep directory structures
img=$(create_image "special" 64)
mount_image "$img"
populate_common "special"
echo "spaces work" | sudo tee "$MOUNT_DIR/file with spaces.txt" >/dev/null
echo "long name" | sudo tee "$MOUNT_DIR/this_is_a_very_long_filename_to_test_ntfs_long_name_support.txt" >/dev/null
sudo mkdir -p "$MOUNT_DIR/deep/nested/directory/structure"
echo "deep" | sudo tee "$MOUNT_DIR/deep/nested/directory/structure/leaf.txt" >/dev/null
umount_image

echo ""
echo "=== All test images created in $IMAGES_DIR/ ==="
ls -lh "$IMAGES_DIR/"
