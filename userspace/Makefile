REACTOS_DIR ?= ../../reactos
NTFS_SRC = $(REACTOS_DIR)/drivers/filesystems/ntfs

CC = gcc
CFLAGS = -O2 -g -Wall -Wno-unused-function -Wno-unused-variable \
         -Wno-multichar -Wno-error -Wno-incompatible-pointer-types -Wno-implicit-function-declaration \
         -include ntfs_mock.h \
         -Istubs \
         -I$(NTFS_SRC) \
         -I$(REACTOS_DIR)/sdk/include/psdk \
         -I$(REACTOS_DIR)/sdk/include \
         -DSTANDALONE_TEST

# Driver source files (compiled unmodified)
NTFS_SRCS = $(NTFS_SRC)/attrib.c \
            $(NTFS_SRC)/btree.c \
            $(NTFS_SRC)/mft.c \
            $(NTFS_SRC)/fcb.c

TARGET = ntfs_test

all: $(TARGET)

# For now, just compile the test harness with the mock.
# Driver sources will be added once the mock compiles cleanly.
# Generate a patched ntfs.h that removes DRIVER_DISPATCH/DRIVER_INITIALIZE forward decls
# Patched copy - remove DRIVER_DISPATCH forward decls
stubs/ntfs.h: $(NTFS_SRC)/ntfs.h
	sed '/^DRIVER_DISPATCH \|^DRIVER_INITIALIZE \|^FAST_IO_/d' $< > $@

# Patched copies of driver .c files that #include "ntfs.h" (quotes = search own dir first)
# We symlink them so #include "ntfs.h" finds stubs/ntfs.h
PATCHED_SRCS = $(patsubst $(NTFS_SRC)/%.c,stubs/%.c,$(NTFS_SRCS))
stubs/%.c: $(NTFS_SRC)/%.c
	ln -sf $(abspath $<) $@

$(TARGET): ntfs_test.c ntfs_mock.h stubs/ntfs.h
	$(CC) $(CFLAGS) -o $@ ntfs_test.c

# Full build with driver sources
full: ntfs_test.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $(TARGET) ntfs_test.c $(NTFS_SRCS)

clean:
	rm -f $(TARGET)

# Create a test NTFS image
test-image:
	dd if=/dev/zero of=test.img bs=1M count=64 status=none
	mkntfs -F -s 512 -L TestVol test.img >/dev/null 2>&1
	@echo "Created test.img"

test: $(TARGET) test-image
	./$(TARGET) test.img

.PHONY: all full clean test test-image
