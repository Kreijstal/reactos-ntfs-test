# ReactOS NTFS Driver Test Suite

Black-box testing of the ReactOS NTFS filesystem driver using QEMU and ntfs-3g.

## Architecture

The test pipeline works as follows:

1. **create_images.sh** creates NTFS disk images on the Linux host using `mkntfs`
   and populates them with test data via ntfs-3g mount. Each image contains a
   `.ntfs_test_marker` file identifying the test suite, plus the test executables.

2. **run_qemu.sh** boots ReactOS in QEMU with the LiveCD ISO as the boot device
   and an NTFS test image as a secondary IDE disk. Serial output (COM1) is
   captured to a log file.

3. **run_tests.sh** orchestrates the full pipeline: creates images, boots QEMU
   for each image, and parses the serial output for PASS/FAIL results.

4. **ntfs_test.exe** (Windows PE binary, cross-compiled) runs inside ReactOS. It
   scans drive letters D:-Z: for the `.ntfs_test_marker` file, then runs the
   appropriate tests and reports results over the COM1 serial port.

## Test Suites

| Suite        | Image Size | Contents                                               |
|--------------|-----------|--------------------------------------------------------|
| basic_read   | 64 MB     | hello.txt, subdir/nested.txt, random.bin with md5      |
| stress       | 128 MB    | 100 small files in many/, 10 MB large.bin              |
| special      | 64 MB     | Spaces in names, long filenames, deep directory nesting |

## Requirements

- `ntfs-3g` / `ntfsprogs` (for `mkntfs` and mounting NTFS images)
- `qemu-system-x86_64`
- A ReactOS LiveCD ISO (recommended) or BootCD ISO
- `x86_64-w64-mingw32-gcc` (to build the test executables)

## Building the Test Executables

```bash
cd test_program
make
```

This cross-compiles `ntfs_test.exe` and `hello_serial.exe` for Win64 PE.

## Building the ReactOS LiveCD

If you only have a bootcd.iso, you need to build the livecd target separately:

```bash
cd /path/to/reactos/build
cmake --build . --target livecd
# Produces: livecd.iso
```

The LiveCD boots directly to a usable desktop without requiring installation,
making it ideal for automated testing.

## Usage

### Full test pipeline (manual mode)

```bash
# Create images and boot QEMU with GUI for each test suite
./run_tests.sh --manual /path/to/livecd.iso

# Inside ReactOS, open Command Prompt and run:
#   D:\ntfs_test.exe
# (drive letter may vary -- try E: F: etc.)
```

### Full test pipeline (automated)

```bash
# Runs headless; requires auto-run mechanism (see TODO below)
./run_tests.sh /path/to/livecd.iso
```

### Individual steps

```bash
# Just create the NTFS test images
./create_images.sh

# Boot QEMU with a specific image
./run_qemu.sh --test-image test_images/basic_read.img livecd.iso
./run_qemu.sh --gui --timeout 300 --test-image test_images/stress.img livecd.iso
```

### Auto-detect ISO

If the ReactOS repo is checked out alongside this repo (i.e., `../reactos/`),
`run_tests.sh` will auto-detect `livecd.iso` or `bootcd.iso` from the build
directory.

## Serial Protocol

The test executable communicates results over COM1 at 115200 baud:

```
TEST_START
INFO test_drive=D:
PASS file_read_hello
FAIL nested_file: cannot open subdir\nested.txt
TEST_DONE <total> <passed> <failed>
```

## TODO

- **Auto-run**: Currently the test exe must be launched manually inside ReactOS.
  To fully automate this, we need one of:
  - Modify the LiveCD ISO to include a startup script or RunOnce registry entry
  - Use an unattend.inf that launches ntfs_test.exe at boot
  - Inject a registry hive modification into the LiveCD
- **CI integration**: GitHub Actions workflow with QEMU
- **Write tests**: Test creating/writing files on NTFS from ReactOS
- **NTFS feature coverage**: Compressed files, encrypted files, alternate data
  streams, hard links, junctions
