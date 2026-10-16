REACTOS_DIR ?= ../reactos
NTFS_SRC = $(REACTOS_DIR)/drivers/filesystems/ntfs

# ---------------------------------------------------------------------------
# Cross-driver gate.  Builds and runs every test against REACTOS_DIR's NTFS
# driver (ours or upstream's) and prints BUILT+PASS / BUILT+FAIL /
# NOT-BUILDABLE(missing symbols) per test.  See gate.sh.
#   make report REACTOS_DIR=~/git/reactos-prebase [REF_DIR=~/git/reactos] [TESTS="test_a test_b"]
# REF_DIR only labels missing symbols with the file that defines them there.
# ---------------------------------------------------------------------------
report:
	./gate.sh $(if $(REF_DIR),-r $(REF_DIR)) $(REACTOS_DIR) $(TESTS)
.PHONY: report

# Per-tree generated headers: the patched ntfs.h and the probed API shape.
# Keyed by the tree's absolute path so two trees never share them.
TREE_KEY := $(subst /,_,$(patsubst /%,%,$(abspath $(REACTOS_DIR))))
GEN := out/$(TREE_KEY)/gen

CC = gcc
CFLAGS = -O2 -g -Wall -Wno-unused-function -Wno-unused-variable \
         -Wno-multichar -Wno-error -Wno-incompatible-pointer-types -Wno-implicit-function-declaration \
         -fshort-wchar \
         -include ntfs_mock.h \
         -I$(GEN) \
         -Istubs \
         -I$(NTFS_SRC) \
         -I$(REACTOS_DIR)/sdk/include/psdk \
         -I$(REACTOS_DIR)/sdk/include \
         -DSTANDALONE_TEST

# Driver source files (compiled unmodified).  Only the units present in the
# tree are used: upstream's driver lacks the module files our tree added.
NTFS_UNITS = attrib btree mft fcb compress lfs lfslog lfsparse lznt1 objid quota \
             reparse security usn
NTFS_SRCS = $(wildcard $(addprefix $(NTFS_SRC)/,$(addsuffix .c,$(NTFS_UNITS)))) \
            upstream_io_shim.c upstream_volbitmap_shim.c

TARGET = ntfs_test

all: $(TARGET)

# For now, just compile the test harness with the mock.
# Driver sources will be added once the mock compiles cleanly.
# Generate a patched ntfs.h that removes DRIVER_DISPATCH/DRIVER_INITIALIZE forward decls
# Patched copy - remove DRIVER_DISPATCH forward decls
stubs/ntfs.h: $(GEN)/ntfs.h $(GEN)/ntfs_features.h
	@:

$(GEN)/ntfs.h: $(NTFS_SRC)/ntfs.h
	@mkdir -p $(GEN)
	sed '/^DRIVER_DISPATCH \|^DRIVER_INITIALIZE \|^FAST_IO_/d' $< > $@

$(GEN)/ntfs_features.h: $(GEN)/ntfs.h ntfs_mock.h probe_features.sh
	./probe_features.sh $@ $(CC) $(filter-out -O2 -g,$(CFLAGS))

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

# Collation-agnostic B-tree tests.  Validate the generalisation of btree.c
# to non-$I30 key types: ULONG ($Q-style) and SID ($O-style).
TEST_BTREE_COLLATION_ULONG = test_btree_collation_ulong
test_btree_collation_ulong: test_btree_collation_ulong.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $@ test_btree_collation_ulong.c $(NTFS_SRCS)

TEST_BTREE_COLLATION_SID = test_btree_collation_sid
test_btree_collation_sid: test_btree_collation_sid.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $@ test_btree_collation_sid.c $(NTFS_SRCS)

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

TEST_SPARSE_CROSS_HOLE = test_sparse_cross_hole
test_sparse_cross_hole: test_sparse_cross_hole.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_sparse_cross_hole.c $(NTFS_SRCS)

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

test-sparse-cross-hole: test_sparse_cross_hole
	rm -f /tmp/test_sparse_cross_hole.img
	./test_sparse_cross_hole

test-attribute-list-migrate: test_attribute_list_migrate
	rm -f /tmp/test_attribute_list_migrate.img
	./test_attribute_list_migrate

TEST_ATTRLIST_NONRES = test_attrlist_nonresident
test_attrlist_nonresident: test_attrlist_nonresident.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_attrlist_nonresident.c $(NTFS_SRCS)

test-attrlist-nonresident: test_attrlist_nonresident
	rm -f /tmp/test_attrlist_nonresident.img
	./test_attrlist_nonresident

# Repro of the on-target undeletable-spilled-hardlinks bug against the real
# captured partition image (read-only; writes go to an in-memory COW overlay).
test_hlt_delete: test_hlt_delete.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_hlt_delete.c $(NTFS_SRCS)

test-hlt-delete: test_hlt_delete
	./test_hlt_delete /tmp/hlt_part1.img

# Hardlink lifecycle regression: two link groups (8.3 + long POSIX names) in
# one directory, spilling the base record and splitting the dir index, then
# deleting every name through the cleanup.c call shape; LinkCount asserted
# after every create and delete.
test_hardlink_groups: test_hardlink_groups.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_hardlink_groups.c $(NTFS_SRCS)

test-hardlink-groups: test_hardlink_groups chk_image
	rm -f /tmp/test_hardlink_groups.img
	./test_hardlink_groups
	./chk_image /tmp/test_hardlink_groups.img
	./chk_image /tmp/test_hardlink_groups.img.full
	@if command -v ntfsls >/dev/null; then \
	    ntfsls -F /tmp/test_hardlink_groups.img >/dev/null && echo "ntfsls end-state: OK"; \
	    ntfsls -F /tmp/test_hardlink_groups.img.full | grep -q "LongNameAliasNumber22" && echo "ntfsls max-fill: OK"; \
	fi
	@if command -v ntfsinfo >/dev/null; then \
	    for n in t tgt2 tc; do \
	        ntfsinfo -F "$$n" -f /tmp/test_hardlink_groups.img.full >/dev/null || exit 1; \
	    done; echo "ntfsinfo max-fill records: OK"; \
	fi

# pacman tzdata shape (Bug 3): many hard-link groups whose targets carry
# resident $DATA, so the base record is near-full when the first link
# arrives; plus the hl2 shape (Bug 1): t + 40 short + 40 long links deleted
# in readdir order with per-step openability/index assertions.
test_pacman_linkgroups: test_pacman_linkgroups.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_pacman_linkgroups.c $(NTFS_SRCS)

test-pacman-linkgroups: test_pacman_linkgroups chk_image
	rm -f /tmp/test_pacman_linkgroups.img
	./test_pacman_linkgroups
	./chk_image /tmp/test_pacman_linkgroups.img

# Poisoned-hl2 evidence image (Bug 1/2): enumeration of the captured
# C:\msys64\tmp\hl2 directory (40 fully-spilled POSIX names) must be
# well-formed, every name openable, and rm-style delete must drain it.
# Read-only: all writes go to the in-memory COW overlay.
test_hl2_poisoned: test_hl2_poisoned.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_hl2_poisoned.c $(NTFS_SRCS)

test-hl2-poisoned: test_hl2_poisoned
	./test_hl2_poisoned /tmp/hl2_part.img

# Consistency-check an arbitrary existing image with the ntfslib checker.
chk_image: chk_image.c $(CHKDSK_SRC) $(CHKDSK_HDRS) $(MKNTFS_OBJS)
	gcc -O2 -g -Wall -Wno-multichar -I$(MKNTFS_DIR) -o $@ chk_image.c $(CHKDSK_SRC) $(MKNTFS_OBJS)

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

# Alternate-data-stream (ADS) tests: NtfsParseStreamPath unit tests +
# named-$DATA create/lookup/write/enumerate/delete against a real image.
TEST_ADS = test_ads
test_ads: test_ads.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -o $(TEST_ADS) test_ads.c $(NTFS_SRCS) $(MKNTFS_OBJS)

test-ads: test_ads
	rm -f /tmp/test_ads.img
	./test_ads

# Bootcd install simulation — full end-to-end: MBR + format + dir tree + file copy
TEST_BOOTCD = test_bootcd_sim
test-bootcd-sim: test_bootcd_sim.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -o $(TEST_BOOTCD) test_bootcd_sim.c $(NTFS_SRCS) $(MKNTFS_OBJS)
	@echo "Built $(TEST_BOOTCD)"

test-bootcd-sim-asan: test_bootcd_sim.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o mkntfs_asan.o $(MKNTFS_DIR)/mkntfs.c
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o attrdef_asan.o $(MKNTFS_DIR)/attrdef.c
	$(CC) $(MKNTFS_CFLAGS) -fsanitize=address -c -o upcase_asan.o $(MKNTFS_DIR)/upcase.c
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -fsanitize=address -o $(TEST_BOOTCD)_asan test_bootcd_sim.c $(NTFS_SRCS) mkntfs_asan.o attrdef_asan.o upcase_asan.o
	@echo "Built $(TEST_BOOTCD)_asan (with AddressSanitizer)"

run-bootcd-sim: test-bootcd-sim
	REACTOS_BUILD=$(REACTOS_DIR)/build REACTOS_SRC=$(REACTOS_DIR) ./$(TEST_BOOTCD) /tmp/test_bootcd.img

TEST_XHCI_CONTROL_TRB = test_xhci_control_trb
test_xhci_control_trb: test_xhci_control_trb.c
	$(CC) -O2 -g -Wall -Wextra -Werror -o $@ test_xhci_control_trb.c

test-xhci-control-trb: test_xhci_control_trb
	./$(TEST_XHCI_CONTROL_TRB)

TEST_FSRL_FILELOCK_MODEL = test_fsrtl_filelock_model
test_fsrtl_filelock_model: test_fsrtl_filelock_model.c
	$(CC) -O0 -g -Wall -Wextra -Werror -pthread -o $@ test_fsrtl_filelock_model.c

test-fsrtl-filelock-model: test_fsrtl_filelock_model
	./$(TEST_FSRL_FILELOCK_MODEL)

clean:
	rm -rf out
	rm -f $(TARGET) $(TEST_RESIDENT) $(TEST_FMTCOPY) $(TEST_FMTCOPY)_asan $(TEST_ADS) \
	      $(TEST_BTREE_INMEM) $(TEST_BTREE_SPLIT) $(TEST_SPARSE_WRITE) \
	      $(TEST_SPARSE_CROSS_HOLE) \
	      $(TEST_ATTRLIST_MIGRATE) $(TEST_BOOTCD) $(TEST_BOOTCD)_asan \
	      $(TEST_RETR_WORKER) $(TEST_RETR_EDGECASES) \
	      $(TEST_VOLMGMT_WORKERS) \
	      $(TEST_METADATA_ROUNDTRIP) $(TEST_SECURITY_ROUNDTRIP) \
	      $(TEST_LZNT1_CODEC) $(TEST_COMPRESSED_READ) \
	      $(TEST_XHCI_CONTROL_TRB) *.o

# Create a test NTFS image
test-image:
	dd if=/dev/zero of=test.img bs=1M count=64 status=none
	mkntfs -F -s 512 -L TestVol test.img >/dev/null 2>&1
	@echo "Created test.img"

test: $(TARGET) test-image
	./$(TARGET) test.img

.PHONY: all full clean test test-chkdsk test-chkdsk-repair test-image test-format-copy test-format-copy-asan run-format-copy \
        test-btree-inmem test-btree-split test-sparse-write test-sparse-cross-hole test-attribute-list-migrate \
        test-ads \
        test-bootcd-sim test-bootcd-sim-asan run-bootcd-sim \
        test-fsctl-retrieval-worker test-fsctl-retrieval-edgecases \
        test-fsctl-volmgmt-workers \
        test-ntfs-metadata-roundtrip \
        test-security-roundtrip \
        test-lznt1-codec test-compressed-read test-xhci-control-trb test-fsrtl-filelock-model \
        test-lfsparse test-lfs-emit test-lfs-wal test-lfs-version test-registry-knobs

# Test: look up 'Application Data' on a real ReactOS NTFS image
test_appdata_lookup: test_appdata_lookup.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -o $@ $< $(NTFS_SRCS)

# FSCTL_GET_RETRIEVAL_POINTERS worker unit test: exercises
# NtfsFillRetrievalPointersFromMcb (attrib.c) against synthesized in-memory
# LARGE_MCBs — no disk image required.
TEST_RETR_WORKER = test_fsctl_retrieval_worker
test_fsctl_retrieval_worker: test_fsctl_retrieval_worker.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_fsctl_retrieval_worker.c $(NTFS_SRCS)

test-fsctl-retrieval-worker: test_fsctl_retrieval_worker
	./$(TEST_RETR_WORKER)

# FSCTL_MOVE_FILE / FSCTL_EXTEND_VOLUME worker unit tests: exercise
# NtfsMoveRunInMcb (pure MCB surgery) and the NtfsExtendVolumeBitmap
# trailing-bit-clear arithmetic against synthesized in-memory MCBs and
# bitmap buffers — no disk image required.  See Kreijstal/reactos#32.
TEST_VOLMGMT_WORKERS = test_fsctl_volmgmt_workers
test_fsctl_volmgmt_workers: test_fsctl_volmgmt_workers.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_fsctl_volmgmt_workers.c $(NTFS_SRCS)

test-fsctl-volmgmt-workers: test_fsctl_volmgmt_workers
	./$(TEST_VOLMGMT_WORKERS)

# FSCTL_GET_RETRIEVAL_POINTERS end-to-end edge-case test: formats a real
# mkntfs image, builds fragmented / sparse / attribute-list-backed $DATA
# attributes, then walks them through the same ReadFileRecord ->
# FindAttribute -> NtfsFillRetrievalPointersFromMcb chain the IRP handler
# uses.  Proves the attribute-list recursion path survives with
# PrepareAttributeContext's deep copy.
TEST_RETR_EDGECASES = test_fsctl_retrieval_edgecases
test_fsctl_retrieval_edgecases: test_fsctl_retrieval_edgecases.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ $< $(NTFS_SRCS) $(MKNTFS_OBJS)

test-fsctl-retrieval-edgecases: test_fsctl_retrieval_edgecases
	rm -f /tmp/test_fsctl_retrieval_edgecases.img
	./$(TEST_RETR_EDGECASES)

# Plan-3 slice 1: reparse-point + object-id worker round-trips.
# Formats a fresh image, synthesises a file record at an unused MFT slot, and
# drives NtfsSet/Get/Delete{ReparsePoint,ObjectId}{OnRecord,FromRecord} through
# a full round-trip (set, read back, delete, read-missing).
TEST_METADATA_ROUNDTRIP = test_ntfs_metadata_roundtrip
test_ntfs_metadata_roundtrip: test_ntfs_metadata_roundtrip.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ $< $(NTFS_SRCS) $(MKNTFS_OBJS)

test-ntfs-metadata-roundtrip: test_ntfs_metadata_roundtrip
	rm -f /tmp/test_ntfs_metadata_roundtrip.img
	./$(TEST_METADATA_ROUNDTRIP)

# Plan-3 slice 2: per-file $SECURITY_DESCRIPTOR round-trip (the NT4-era
# legacy form — NOT \$Secure:$SDS).  Same shape as test_ntfs_metadata_roundtrip.c
# but targets NtfsSet/Get/DeleteSecurityOnRecord workers from security.c.
# See Kreijstal/reactos#36.
TEST_SECURITY_ROUNDTRIP = test_security_roundtrip
test_security_roundtrip: test_security_roundtrip.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ $< $(NTFS_SRCS) $(MKNTFS_OBJS)

test-security-roundtrip: test_security_roundtrip
	rm -f /tmp/test_security_roundtrip.img
	./$(TEST_SECURITY_ROUNDTRIP)

# Issue #35: LZNT1 codec unit test (slice 1a, decompression only).
# Pure in-memory vectors against NtfsLznt1Decompress — no disk, no MCB.
TEST_LZNT1_CODEC = test_lznt1_codec
test_lznt1_codec: test_lznt1_codec.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRC)/lznt1.c
	$(CC) $(CFLAGS) -O0 -o $@ test_lznt1_codec.c $(NTFS_SRC)/lznt1.c

test-lznt1-codec: test_lznt1_codec
	./$(TEST_LZNT1_CODEC)

# Issue #35: compressed-$DATA read dispatch test.  Synthesises an MCB
# (raw CU + compressed CU + sparse CU) and walks NtfsCompressedReadLogicalEx
# through each case against an in-memory LCN-space callback.
TEST_COMPRESSED_READ = test_compressed_read
test_compressed_read: test_compressed_read.c ntfs_mock.h stubs/ntfs.h \
                      $(NTFS_SRC)/lznt1.c $(NTFS_SRC)/compress.c
	$(CC) $(CFLAGS) -O0 -o $@ test_compressed_read.c \
	    $(NTFS_SRC)/lznt1.c $(NTFS_SRC)/compress.c

test-compressed-read: test_compressed_read
	./$(TEST_COMPRESSED_READ)

# Disk-quota round-trip test (Kreijstal/reactos#37).
# Pure in-memory $Q/$O stand-in, exercises the SID-indexed worker-shape
# contract without depending on the kernel workers being hooked up yet.
TEST_QUOTA_ROUNDTRIP = test_quota_roundtrip
test_quota_roundtrip: test_quota_roundtrip.c ntfs_mock.h stubs/ntfs.h
	$(CC) $(CFLAGS) -O0 -o $@ test_quota_roundtrip.c

test-quota-roundtrip: test_quota_roundtrip
	./$(TEST_QUOTA_ROUNDTRIP)

# End-to-end kernel worker test: formats a real mkntfs image, synthesises
# a \$Extend\$Quota file record with empty $Q / $O INDEX_ROOTs, and drives
# NtfsQuota{Set,Get,Enumerate,Delete}Entry through a full round-trip.
# Exercises the generalised btree.c collation path (ULONG + SID).
TEST_QUOTA_KERNEL = test_quota_kernel
test_quota_kernel: test_quota_kernel.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ test_quota_kernel.c $(NTFS_SRCS) $(MKNTFS_OBJS)

test-quota-kernel: test_quota_kernel
	rm -f /tmp/test_quota_kernel.img
	./$(TEST_QUOTA_KERNEL)

# $LogFile Phase 0 / Phase 1 parser unit test (Kreijstal/reactos#34).
# Pure in-memory RSTR + RCRD round-trip against NtfsLfsParseRestartPage /
# NtfsLfsParseRecordPage — no disk image, no mkntfs fixture.  Validates
# magic + USA fixup + clean-shutdown landmark read-back.
TEST_LFSPARSE = test_lfsparse
test_lfsparse: test_lfsparse.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_lfsparse.c $(NTFS_SRCS)

test-lfsparse: test_lfsparse
	./$(TEST_LFSPARSE)

# $LogFile restart-page VERSION gate (LFS 2.0 interop).  Drives
# NtfsLfsEvaluateRestartPair — the worker behind the mount-time
# NtfsLfsCheckCleanShutdown — with pages produced by the driver's own
# NtfsLfsBuildRestartPage: clean 1.x stays writable, clean 2.0 sets
# Vcb->LogFileVersionUnsupported (mount gates the volume read-only),
# dirty/corrupt/blank pages keep today's Phase-1 behavior.
TEST_LFS_VERSION = test_lfs_version
test_lfs_version: test_lfs_version.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_lfs_version.c $(NTFS_SRCS)

test-lfs-version: test_lfs_version
	./$(TEST_LFS_VERSION)

# Control\FileSystem registry knob validation (NtfsDisableLastAccessUpdate /
# NtfsDisable8dot3NameCreation / NtfsMftZoneReservation).  Header-only test
# of the pure NtfsSanitizeRegistryUlong helper: defaults, in-range
# pass-through, out-of-range fallback-to-default.
TEST_REGISTRY_KNOBS = test_registry_knobs
test_registry_knobs: test_registry_knobs.c ntfs_mock.h stubs/ntfs.h
	$(CC) $(CFLAGS) -O0 -o $@ test_registry_knobs.c

test-registry-knobs: test_registry_knobs
	./$(TEST_REGISTRY_KNOBS)

# $LogFile Phase 2 slice 1: write-side emission layer (Kreijstal/reactos#34).
# Pure in-memory: emits records via NtfsLfsEmitRecord into an image buffer
# and verifies they round-trip through the Phase-0 parser (RSTR + RCRD), that
# the USA fixups are correct, the LSN encoding inverts, and the restart-area
# dirty/clean landmark flips as expected.  No disk image, no mkntfs fixture.
TEST_LFS_EMIT = test_lfs_emit
test_lfs_emit: test_lfs_emit.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS)
	$(CC) $(CFLAGS) -O0 -o $@ test_lfs_emit.c $(NTFS_SRCS)

test-lfs-emit: test_lfs_emit
	./$(TEST_LFS_EMIT)

# $LogFile Phase 2 slice 2: live write-ahead-logging (WAL) wiring.
# Drives NtfsLfsLogMetadataPage / NtfsLfsSetVolumeDirty / NtfsLfsDismountFlush
# through a real DEVICE_EXTENSION-backed context (lfslog.c) over the real
# emission layer (lfs.c), with a synthetic $LogFile/$Volume backing store and
# a write-order log.  Asserts the runtime gate (no-op when OFF), WAL ordering
# (log written before metadata), page-LSN stamping, the $Volume DIRTY
# handshake, and cursor advance across a page boundary.  Links only lfs.c +
# lfslog.c with local stubs for the attrib.c/mft.c helpers.
TEST_LFS_WAL = test_lfs_wal
test_lfs_wal: test_lfs_wal.c ntfs_mock.h stubs/ntfs.h \
              $(NTFS_SRC)/lfs.c $(NTFS_SRC)/lfslog.c
	$(CC) $(CFLAGS) -O0 -o $@ test_lfs_wal.c \
	    $(NTFS_SRC)/lfs.c $(NTFS_SRC)/lfslog.c

test-lfs-wal: test_lfs_wal
	./$(TEST_LFS_WAL)

# $UsnJrnl first-slice worker tests (Kreijstal/reactos#33).
# Builds a synthetic $UsnJrnl MFT record with $Max (resident) + $J (non-resident)
# and exercises NtfsUsnEmitRecord / NtfsUsnReadRange / NtfsUsnEnumerate.
TEST_USN_WORKERS = test_usn_workers
test_usn_workers: test_usn_workers.c ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ test_usn_workers.c $(NTFS_SRCS) $(MKNTFS_OBJS)

test-usn-workers: test_usn_workers
	rm -f /tmp/test_usn_workers.img
	./$(TEST_USN_WORKERS)

# $UsnJrnl FSCTL contract test (same fixture but driven through IRP-shaped
# helpers defined in test_fsctl_usn_advanced_fixture.c).
TEST_FSCTL_USN_ADV = test_fsctl_usn_advanced
test_fsctl_usn_advanced: test_fsctl_usn_advanced.c test_fsctl_usn_advanced_fixture.c \
                         ntfs_mock.h stubs/ntfs.h $(NTFS_SRCS) $(MKNTFS_OBJS)
	$(CC) $(CFLAGS) -I$(MKNTFS_DIR) -O0 -o $@ test_fsctl_usn_advanced.c \
	    test_fsctl_usn_advanced_fixture.c $(NTFS_SRCS) $(MKNTFS_OBJS)

test-fsctl-usn-advanced: test_fsctl_usn_advanced
	rm -f /tmp/test_fsctl_usn_advanced.img
	./$(TEST_FSCTL_USN_ADV)

# ---------------------------------------------------------------------------
# NTFS chkdsk (consistency checker + safe repair) core test.
# Standalone: chkdsk.c depends only on ntfs_types.h + MKNTFS_IO, so this does
# NOT use ntfs_mock.h or the driver sources. Validated against real mkntfs
# images (needs ntfsprogs `mkntfs` on PATH).
TEST_CHKDSK = test_chkdsk
CHKDSK_SRC  = $(MKNTFS_DIR)/chkdsk.c $(MKNTFS_DIR)/chkscan.c $(MKNTFS_DIR)/chkrepair.c
CHKDSK_HDRS = $(MKNTFS_DIR)/chkdsk.h $(MKNTFS_DIR)/chkint.h $(MKNTFS_DIR)/ntfspriv.h \
              $(MKNTFS_DIR)/mkntfs.h $(MKNTFS_DIR)/ntfs_types.h
test_chkdsk: test_chkdsk.c $(CHKDSK_SRC) $(CHKDSK_HDRS) $(MKNTFS_OBJS)
	gcc -O2 -g -Wall -Wno-multichar -I$(MKNTFS_DIR) -o $@ test_chkdsk.c $(CHKDSK_SRC) $(MKNTFS_OBJS)

test-chkdsk: test_chkdsk
	rm -f /tmp/test_chkdsk.img
	./$(TEST_CHKDSK)

# NTFS chkdsk corruption-injection + detection/repair tests.
# Injectors (chk_inject.c) + this test link the chkdsk core standalone; the
# populated image comes from the sibling driver-written test_format_copy.
TEST_CHKREPAIR = test_chkdsk_repair
test_chkdsk_repair: test_chkdsk_repair.c chk_inject.c $(CHKDSK_SRC) $(CHKDSK_HDRS) chk_inject.h $(MKNTFS_OBJS)
	gcc -O2 -g -Wall -Wno-multichar -I$(MKNTFS_DIR) -o $@ \
	    test_chkdsk_repair.c chk_inject.c $(CHKDSK_SRC) $(MKNTFS_OBJS)

test-chkdsk-repair: test_chkdsk_repair test_format_copy
	rm -f /tmp/test_chkrepair_base.img /tmp/test_chkrepair_work.img
	./$(TEST_CHKREPAIR)

# S8 Windows-oracle corpus builder: emits MBR-wrapped NTFS .img files (one
# NTFS partition at LBA 2048) that our repair engine has fixed, so real
# Windows chkdsk /f can verify them.  Same chkdsk core + injectors, offset-
# shifted so our repair and Windows see identical partition bytes.
win_corpus: win_corpus.c chk_inject.c $(CHKDSK_SRC) $(CHKDSK_HDRS) chk_inject.h $(MKNTFS_OBJS)
	gcc -O2 -g -Wall -Wno-multichar -I$(MKNTFS_DIR) -o $@ \
	    win_corpus.c chk_inject.c $(CHKDSK_SRC) $(MKNTFS_OBJS)

win-corpus: win_corpus test_format_copy

# chk_image consumes these objects; the rule above expands MKNTFS_OBJS before
# it is defined, so restate the dependency here where it is visible.
chk_image: mkntfs.o attrdef.o upcase.o
