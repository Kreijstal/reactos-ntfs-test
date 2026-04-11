REACTOS_DIR ?= ../reactos
NTFS_SRC = $(REACTOS_DIR)/drivers/filesystems/ntfs

CC = gcc
CFLAGS = -O2 -g -Wall -Wno-unused-function -Wno-unused-variable \
         -Wno-multichar -Wno-error -Wno-incompatible-pointer-types -Wno-implicit-function-declaration \
         -fshort-wchar \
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

$(TARGET): ntfs_test.c ntfs_mock.h stubs/ntfs.h
	$(CC) $(CFLAGS) -o $@ ntfs_test.c

# Full build with driver sources
full: ntfs_test.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $(TARGET) ntfs_test.c $(NTFS_SRCS)

# Test for InternalSetResidentAttributeLength bug (resident $DATA growth)
TEST_RESIDENT = test_resident_grow
test-resident-grow: test_resident_grow.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $(TEST_RESIDENT) test_resident_grow.c $(NTFS_SRCS)
	@echo "Running resident attribute growth test..."
	./$(TEST_RESIDENT)

# Pure in-memory B-tree test (no disk I/O, fastest iteration)
TEST_BTREE_INMEM = test_btree_inmem
test_btree_inmem: test_btree_inmem.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $@ test_btree_inmem.c $(NTFS_SRCS)

# B-tree integration test against a real mkntfs-formatted image
TEST_BTREE_SPLIT = test_btree_split
test_btree_split: test_btree_split.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $@ test_btree_split.c $(NTFS_SRCS)

# Sparse-write hole-fill test (Phase 3.1).  Builds a synthetic sparse $DATA
# attribute, calls WriteAttribute into the hole, and verifies the data
# round-trips through ReadAttribute after the splice.
TEST_SPARSE_WRITE = test_sparse_write
test_sparse_write: test_sparse_write.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_sparse_write.c $(NTFS_SRCS)

# $ATTRIBUTE_LIST migration test (Phase 4A/B/C).  Builds a synthetic file
# record holding one non-resident attribute and calls MigrateAttributeToList
# directly, then re-reads both base and child to verify on-disk persistence.
TEST_ATTRLIST_MIGRATE = test_attribute_list_migrate
test_attribute_list_migrate: test_attribute_list_migrate.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_attribute_list_migrate.c $(NTFS_SRCS)

test-btree-inmem: test_btree_inmem
	./test_btree_inmem

test-btree-split: test_btree_split
	./test_btree_split

test-sparse-write: test_sparse_write
	rm -f /tmp/test_sparse.img
	./test_sparse_write

test-attribute-list-migrate: test_attribute_list_migrate
	rm -f /tmp/test_attribute_list_migrate.img
	./test_attribute_list_migrate

# mkntfs portable formatter sources (compiled WITHOUT the mock header)
MKNTFS_DIR = $(REACTOS_DIR)/sdk/lib/fslib/ntfslib
MKNTFS_SRCS = $(MKNTFS_DIR)/mkntfs.c $(MKNTFS_DIR)/attrdef.c $(MKNTFS_DIR)/upcase.c
MKNTFS_CFLAGS = -O2 -g -Wall -Wno-unused-function -I$(MKNTFS_DIR)

# Compile mkntfs object files separately (no -include ntfs_mock.h)
mkntfs.o: $(MKNTFS_DIR)/mkntfs.c $(MKNTFS_DIR)/mkntfs.h $(MKNTFS_DIR)/ntfs_types.h
	$(CC) $(MKNTFS_CFLAGS) -c -o $@ $<
attrdef.o: $(MKNTFS_DIR)/attrdef.c $(MKNTFS_DIR)/ntfs_types.h
	$(CC) $(MKNTFS_CFLAGS) -c -o $@ $<
upcase.o: $(MKNTFS_DIR)/upcase.c $(MKNTFS_DIR)/ntfs_types.h
	$(CC) $(MKNTFS_CFLAGS) -c -o $@ $<
MKNTFS_OBJS = mkntfs.o attrdef.o upcase.o

# Format + copy test: combines mkntfs formatter with NTFS driver
TEST_FMTCOPY = test_format_copy
test-format-copy: test_format_copy.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -o $(TEST_FMTCOPY) test_format_copy.c $(NTFS_SRCS) $(MKNTFS_OBJS)
	@echo "Built $(TEST_FMTCOPY)"

test-format-copy-asan: test_format_copy.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS:.o=_asan.o)
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o mkntfs_asan.o $(MKNTFS_DIR)/mkntfs.c
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o attrdef_asan.o $(MKNTFS_DIR)/attrdef.c
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o upcase_asan.o $(MKNTFS_DIR)/upcase.c
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -fsanitize=address -o $(TEST_FMTCOPY)_asan test_format_copy.c $(NTFS_SRCS) mkntfs_asan.o attrdef_asan.o upcase_asan.o
	@echo "Built $(TEST_FMTCOPY)_asan (with AddressSanitizer)"

run-format-copy: test-format-copy
	./$(TEST_FMTCOPY) /tmp/test_fmtcopy.img

clean:
	rm -f $(TARGET) $(TEST_RESIDENT) $(TEST_FMTCOPY) $(TEST_FMTCOPY)_asan \
	      $(TEST_BTREE_INMEM) $(TEST_BTREE_SPLIT) $(TEST_SPARSE_WRITE) \
	      $(TEST_ATTRLIST_MIGRATE) *.o

# Create a test NTFS image
test-image:
	dd if=/dev/zero of=test.img bs=1M count=64 status=none
	mkntfs -F -s 512 -L TestVol test.img >/dev/null 2>&1
	@echo "Created test.img"

test: $(TARGET) test-image
	./$(TARGET) test.img

.PHONY: all full clean test test-image test-format-copy test-format-copy-asan run-format-copy \
        test-btree-inmem test-btree-split test-sparse-write test-attribute-list-migrate
