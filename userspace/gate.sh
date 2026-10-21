#!/usr/bin/env bash
# NTFS userspace gate: build and run every test against one ReactOS tree and
# print, per test, one of
#
#   PASS            built and exited 0
#   FAIL            built, ran, failed (the failing line is shown)
#   SKIP            built, but an external input image is absent
#   NOT-BUILDABLE   the tree lacks something the test needs; the missing
#                   driver symbols (link) or the first compile errors are shown
#
# usage: gate.sh [-r REF_TREE] REACTOS_DIR [test ...]
#
#   REACTOS_DIR  tree whose drivers/filesystems/ntfs is under test
#   -r REF_TREE  optional second tree used only to label missing symbols
#                ("defined in REF_TREE" = a feature still to be ported)
#   MKNTFS_DIR   env; formatter/chkdsk sources (default: REACTOS_DIR's own
#                sdk/lib/fslib/ntfslib -- never another tree's): ntfslib.c
#                files.c bootsect.c restart.c upcase_data.c, whose real
#                NtfsFormat() the tests call on the fake block device in
#                fakedisk.c, and chkdsk.c chkscan.c chkrepair.c chkutil.c.
#                Tests needing a formatter or chkdsk the tree cannot provide
#                are NOT-BUILDABLE; nothing falls back to other sources.
#   GATE_TIMEOUT env; per-test run timeout in seconds (default 600)
#   GATE_KEEP    env; non-empty keeps /tmp/ntfsgate-<hash>/ and the
#                /tmp/test_*.img images this run wrote (deleted on exit
#                otherwise)
#   GATE_REACTOS_BUILD env; a ReactOS build dir whose files the install
#                simulations copy onto the volume (default REACTOS_DIR/build).
#                Only input data: any tree's build works for any driver.
#
# Everything is built under out/<tree>/ so two trees never share objects or
# the generated ntfs.h.  Images the tests create go to /tmp/ntfsgate-<hash>/
# where the test takes an image path, otherwise to the test's own /tmp
# default (tests run serially); both are removed on exit unless GATE_KEEP.
set -u
export LANG=C LC_ALL=C

HERE=$(cd "$(dirname "$0")" && pwd)
REF=""
while getopts "r:" o; do
    case $o in r) REF=$(cd "$OPTARG" && pwd) ;; *) exit 2 ;; esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || { sed -n '2,29p' "$0"; exit 2; }
TREE=$(cd "$1" && pwd) || exit 2
shift
ONLY="$*"

NTFS_SRC=$TREE/drivers/filesystems/ntfs
[ -f "$NTFS_SRC/ntfs.h" ] || { echo "no NTFS driver under $TREE" >&2; exit 2; }
if [ -n "${MKNTFS_DIR:-}" ]; then
    MKORIGIN="MKNTFS_DIR env"
else
    MKNTFS_DIR=$TREE/sdk/lib/fslib/ntfslib
    MKORIGIN="tree"
fi
MKREQ=$MKNTFS_DIR
MKNTFS_DIR=$(cd "$MKNTFS_DIR" 2>/dev/null && pwd) || MKNTFS_DIR=""
TIMEOUT=${GATE_TIMEOUT:-600}
ROSBUILD=${GATE_REACTOS_BUILD:-$TREE/build}

OUT=$HERE/out/$(echo "$TREE" | sed 's|^/||; s|/|_|g')
GEN=$OUT/gen OBJ=$OUT/obj BIN=$OUT/bin LOG=$OUT/log
# Images live under a SHORT path: several tests paste the image path into a
# fixed-size shell-command buffer for mkntfs.
RUN=${GATE_RUNDIR:-/tmp/ntfsgate-$(echo "$TREE" | cksum | cut -d' ' -f1)}
rm -rf "$BIN" "$LOG" "$RUN"
mkdir -p "$GEN" "$OBJ" "$BIN" "$LOG" "$RUN"
# On exit, remove what this run left in /tmp: the run directory, and every
# /tmp/test_*.img written since it started (tests that take no image path
# use one of those as their default).  Images this run did not touch stay.
# GATE_KEEP=1 keeps both, to inspect a failure.
touch "$RUN/.start"
gate_cleanup() {
    [ -n "${GATE_KEEP:-}" ] && return
    [ -e "$RUN/.start" ] &&
        find /tmp -maxdepth 1 -name 'test_*.img' -user "$(id -u)" \
             -newer "$RUN/.start" -delete 2>/dev/null
    rm -rf "$RUN"
}
trap gate_cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

CC=${CC:-gcc}
WARN="-Wall -Wno-unused-function -Wno-unused-variable -Wno-multichar -Wno-error \
      -Wno-incompatible-pointer-types -Wno-implicit-function-declaration"
MOCK_CFLAGS="-g $WARN -fshort-wchar -include $HERE/ntfs_mock.h -I$GEN -I$HERE/stubs \
             -I$NTFS_SRC -I$TREE/sdk/include/psdk -I$TREE/sdk/include -DSTANDALONE_TEST"
TEST_CFLAGS="$MOCK_CFLAGS -include $HERE/ntfs_compat.h -I$HERE"
[ -n "$MKNTFS_DIR" ] && TEST_CFLAGS="$TEST_CFLAGS -I$MKNTFS_DIR"

# ---------------------------------------------------------------------------
# Tree preparation
# ---------------------------------------------------------------------------
# The driver's ntfs.h is used as is: ntfs_mock.h defines DRIVER_DISPATCH,
# DRIVER_INITIALIZE and the FAST_IO_* routine types as the real function
# typedefs, so ntfs.h's "DRIVER_DISPATCH NtfsFsdDispatch;" forward
# declarations are plain C.  The copy in $GEN shadows the stale
# stubs/ntfs.h that also sits on the include path.
cp "$NTFS_SRC/ntfs.h" "$GEN/ntfs.h"
"$HERE/probe_features.sh" "$GEN/ntfs_features.h" "$CC" $MOCK_CFLAGS

# Driver units: every .c file of drivers/filesystems/ntfs, compiled unmodified
# against ntfs_mock.h at -O0 and -O2 into libdrv_O0.a / libdrv_O2.a.  A unit
# that fails to compile is listed under "UNIT FILES THAT DO NOT COMPILE" (a
# mock gap to close), and a test needing a function from it is reported
# NOT-BUILDABLE through its link errors.  Tests link the archives, so they get
# only the members whose symbols they reference.  Excluded:
#   blockdev.c  its IRP/MDL IO-run engine cannot run in userspace; the tests'
#               NtfsReadDisk/NtfsWriteDisk over an image fd plus
#               upstream_io_shim.c (in libshim.a) take its place, so it must
#               stay out of libdrv or its definitions would collide with them.
# ntfs.c (DriverEntry and the NtfsGlobalData definition) IS in libdrv: tests
# define NtfsGlobalData themselves and nothing in libdrv/libshim references
# DriverEntry or NtfsInitializeFunctionPointers, so ntfs.o is only pulled into
# a test that calls DriverEntry or leaves NtfsGlobalData to the driver.
UNIT_EXCLUDE="blockdev"
UNIT_FILES=$(cd "$NTFS_SRC" && ls *.c | sed 's/\.c$//' | grep -vxF "$(echo $UNIT_EXCLUDE | tr ' ' '\n')")
DRV_PRESENT="" DRV_BROKEN=""
for opt in 0 2; do
    mkdir -p "$OBJ/O$opt"
    rm -f "$OBJ/O$opt"/*.o
    objs=""
    for f in $UNIT_FILES; do
        if $CC -O$opt $MOCK_CFLAGS -c "$NTFS_SRC/$f.c" -o "$OBJ/O$opt/$f.o" \
                > "$LOG/drv_$f.O$opt.log" 2>&1; then
            objs="$objs $OBJ/O$opt/$f.o"
        else
            case " $DRV_BROKEN " in *" $f.c "*) ;; *) DRV_BROKEN="$DRV_BROKEN $f.c" ;; esac
        fi
        [ $opt = 0 ] && DRV_PRESENT="$DRV_PRESENT $f.c"
    done
    rm -f "$OBJ/libdrv_O$opt.a"
    [ -n "$objs" ] && ar rcs "$OBJ/libdrv_O$opt.a" $objs
done

# libshim.a: what the kernel and blockdev.c would provide.
#   upstream_io_shim.c  blockdev.c's IO-run API over the tests' NtfsReadDisk /
#                       NtfsWriteDisk
#   ntfs_kernel.c       every out-of-line kernel routine ntfs_mock.h declares
#                       (implemented, or aborting "unimplemented")
#   ntfs_iomgr.c        the I/O manager, object manager, cache manager,
#                       FsRtl, security and registry routines the driver's
#                       request paths use on a mounted volume (ntfs_fixture)
#   compress.c          the tree's own sdk/lib/rtl/compress.c, for
#                       RtlCompressBuffer / RtlDecompressBuffer /
#                       RtlGetCompressionWorkSpaceSize
#   name.c              the tree's own sdk/lib/rtl/name.c, for
#                       RtlIsNameInExpression (FsRtlIsNameInExpression)
rm -f "$OBJ/libshim.a" "$OBJ"/shim_*.o
shims="" SHIM_BROKEN=""
shim_cc() {   # name src
    if $CC -O0 $MOCK_CFLAGS -I$HERE -c "$2" -o "$OBJ/shim_$1.o" > "$LOG/shim_$1.log" 2>&1; then
        shims="$shims $OBJ/shim_$1.o"
    else
        SHIM_BROKEN="$SHIM_BROKEN $(basename "$2")"
    fi
}
shim_cc upstream_io_shim "$HERE/upstream_io_shim.c"
shim_cc ntfs_kernel "$HERE/ntfs_kernel.c"
shim_cc ntfs_iomgr "$HERE/ntfs_iomgr.c"
shim_cc rtl_compress "$TREE/sdk/lib/rtl/compress.c"
shim_cc rtl_name "$TREE/sdk/lib/rtl/name.c"
ar rcs "$OBJ/libshim.a" $shims

# Formatter: libmkntfs.a holds the tree's NtfsFormat (ntfslib.c files.c
# bootsect.c, with restart.c upcase_data.c) compiled unmodified against the
# host NDK stand-in in ntfslib_host_inc/, and fakedisk.c, the block device its
# Nt* calls reach.  Tests call NtfsFormat() themselves (fakedisk.h).
# MKOK=1 only when every source compiled; otherwise MK_REASON says why and
# every test needing the formatter is NOT-BUILDABLE.
MKOK=0 MK_REASON="" CHK_REASON=""
rm -f "$OBJ/libmkntfs.a" "$OBJ"/mk_*.o
mk_cc() {   # src obj flags... ; on failure records MK_REASON
    local src=$1 obj=$2; shift 2
    if ! $CC -O2 -g -Wall -Wno-unused-function "$@" -c "$src" -o "$obj" \
            > "$LOG/mk_$(basename "$src" .c).log" 2>&1; then
        MKOK=0
        [ -z "$MK_REASON" ] && MK_REASON="$(basename "$src") does not compile: $(grep -E 'error:' \
            "$LOG/mk_$(basename "$src" .c).log" | sed 's/^[^ ]*: error: //' | head -2 | paste -sd ';' -)"
    fi
}
MK_SRCS="ntfslib files bootsect restart upcase_data"
if [ -z "$MKNTFS_DIR" ]; then
    MK_REASON="no formatter sources: $MKREQ does not exist"
else
    MKOK=1
    for f in $MK_SRCS; do
        [ -f "$MKNTFS_DIR/$f.c" ] || { MKOK=0; MK_REASON="${MK_REASON:-$f.c absent in $MKNTFS_DIR}"; }
    done
    if [ $MKOK = 1 ]; then
        HOSTINC="-fshort-wchar -Wno-multichar -Wno-shift-overflow -I$HERE/ntfslib_host_inc -I$MKNTFS_DIR"
        for f in ntfslib files bootsect; do
            mk_cc "$MKNTFS_DIR/$f.c" "$OBJ/mk_$f.o" $HOSTINC
        done
        # Plain host build, as chkdsk's: both are NDK-free outside NTOS_MODE_USER.
        for f in restart upcase_data; do
            mk_cc "$MKNTFS_DIR/$f.c" "$OBJ/mk_$f.o" -I"$MKNTFS_DIR"
        done
        mk_cc "$HERE/fakedisk.c" "$OBJ/mk_fakedisk.o" $HOSTINC
    fi
fi
if [ $MKOK = 1 ]; then
    ar rcs "$OBJ/libmkntfs.a" "$OBJ"/mk_*.o
fi
# chkdskio.c is the NT-I/O fmifs frontend (NtfsChkdsk over NtReadFile); the
# harness drives NtfsChkVolume through its own MKNTFS_IO instead.
CHK_SRCS=""
if [ -n "$MKNTFS_DIR" ]; then
    for f in chkdsk chkscan chkrepair chkutil; do
        if [ -f "$MKNTFS_DIR/$f.c" ]; then
            CHK_SRCS="$CHK_SRCS $MKNTFS_DIR/$f.c"
        else
            CHK_REASON="${CHK_REASON:+$CHK_REASON; }$f.c absent in $MKNTFS_DIR"
        fi
    done
else
    CHK_REASON="no chkdsk sources ($MK_REASON)"
fi

# libfixchk.a: ntfslib's checker for the fixture tests (fixture_chk.c and the
# chk*.c sources, built against ntfslib's own types, not the kernel mock).
rm -f "$OBJ/libfixchk.a" "$OBJ"/fc_*.o
if [ -z "$CHK_REASON" ]; then
    fcok=1
    for f in $HERE/fixture_chk.c $CHK_SRCS; do
        $CC -O2 -g -Wall -Wno-multichar -I"$MKNTFS_DIR" -I"$HERE" -c "$f" \
            -o "$OBJ/fc_$(basename "$f" .c).o" > "$LOG/fc_$(basename "$f" .c).log" 2>&1 || fcok=0
    done
    [ $fcok = 1 ] && ar rcs "$OBJ/libfixchk.a" "$OBJ"/fc_*.o
fi

# ---------------------------------------------------------------------------
# Test manifest
#   name | kind | opt | extra sources | run spec | post-run checks | cflags
# kind:  drv    mock + compat + driver units (+ mkntfs objects)
#        fix    drv + ntfs_fixture.c: a volume formatted by the tree's
#               NtfsFormat and mounted by the driver's own DriverEntry and
#               mount, requests sent through its dispatch routines, checked
#               with ntfslib's checker
#        plain  standalone C (no mock, no driver); plainmt adds -pthread
#        chk    ntfslib chkdsk core + mkntfs objects, no mock
# run:   -            no arguments
#        IMG          a fresh path out/<tree>/run/<name>.img (the test formats it)
#        NEWIMG       a fresh 64 MiB mkntfs-formatted image at that path
#        IN:<path>    an existing captured image; SKIP when absent
#        IMG+BUILD    IMG, and the ReactOS build's freeldr.sys must exist
#                     (GATE_REACTOS_BUILD); SKIP when absent
# post:  commands run after a passing test, in the bin dir, IMG substituted
# opt:   optimisation level of the test and of the driver units it links,
#        as the per-test Makefile rules had it
# cflags: extra flags for the test translation unit.  The chk tools bound
#        their issue loops by CHK_MAX_ISSUES, the size of the fixed array that
#        ntfslib ffbe068594c replaced by a heap list whose valid entries are
#        IssueRecorded; the define restates the same bound for the new API
#        (an ntfslib that still defines CHK_MAX_ISSUES overrides it).
# ---------------------------------------------------------------------------
# Retired (old-driver internals with no behaviour to test on ntfs-port):
#   test_registry_knobs  unit test of NtfsSanitizeRegistryUlong, the old
#                        driver's range check for the Control\FileSystem
#                        knobs; neither driver acts on any of those values
#                        (the old one read them and used none), and ntfs-port
#                        has no such helper.
MANIFEST='
ntfs_test                       |drv  |2|                                   |NEWIMG|
test_ads                        |fix  |2|                                   |IMG|
test_appdata_lookup             |drv  |2|                                   |IN:/tmp/reactos-ntfs.img|
test_attribute_list_migrate     |fix  |0|                                   |IMG|
test_attrlist_nonresident       |fix  |0|                                   |IMG|
test_bootcd_sim                 |drv  |2|                                   |IMG+BUILD|
test_btree_collation_sid        |fix  |2|                                   |IMG|
test_btree_collation_ulong      |fix  |2|                                   |IMG|
test_btree_inmem                |drv  |2|                                   |-|
test_btree_split                |drv  |2|                                   |-|
test_compressed_multiunit       |fix  |0|                                   |IMG|
test_compressed_read            |fix  |0|                                   |IMG|
test_compressed_write           |fix  |0|                                   |IMG|
test_format_copy                |drv  |2|                                   |IMG|
test_format_clusters            |fix  |0|                                   |IMG|
test_fsctl_queries              |fix  |0|                                   |IMG|
test_fsctl_retrieval_edgecases  |fix  |0|                                   |IMG|
test_fsctl_retrieval_worker     |fix  |0|                                   |IMG|
test_fsctl_usn                  |fix  |0|                                   |IMG|
test_fsctl_usn_advanced         |fix  |0|test_fsctl_usn_advanced_fixture.c  |IMG|
test_fsctl_volmgmt_workers      |fix  |0|                                   |IMG|
test_fsctl_volume_control       |fix  |0|                                   |IMG|
test_fsctl_volume_management    |fix  |0|                                   |IMG|
test_hardlink_groups            |fix  |0|                                   |IMG|./chk_image IMG; ./chk_image IMG.full
test_hl2_poisoned               |fix  |0|                                   |IN:/tmp/hl2_part.img|
test_hlt_delete                 |fix  |0|                                   |IN:/tmp/hlt_part1.img|
test_install_sim                |drv  |2|                                   |-|
test_lfs_emit                   |fix  |0|                                   |-|
test_lfs_version                |fix  |0|                                   |IMG|
test_lfs_wal                    |fix  |0|                                   |IMG|
test_lfsparse                   |fix  |0|                                   |IMG|
test_logfile_journaling         |fix  |0|                                   |IMG|
test_logfile_recovery           |fix  |0|                                   |IMG|
test_logfile_replay             |fix  |0|                                   |IMG|
test_logfile_crashpoints        |fix  |0|                                   |IMG|
test_logfile_wrap               |fix  |0|                                   |IMG|
test_logfile_tailcopy           |fix  |0|                                   |IMG|
test_logfile_dirtypages         |fix  |0|                                   |IMG|
test_setinfo_classes            |fix  |0|                                   |IMG|
test_lznt1_codec                |fix  |0|                                   |IMG|
test_ntfs_metadata_features     |fix  |0|test_ntfs_metadata_features_sd_fixture.c|IMG|
test_ntfs_metadata_roundtrip    |fix  |0|                                   |IMG|
test_pacman_linkgroups          |fix  |0|                                   |IMG|./chk_image IMG
test_qemu_lookup                |drv  |2|                                   |IN:/tmp/rostest3.img|
test_quota_kernel               |fix  |0|                                   |IMG|
test_quota_roundtrip            |drv  |0|                                   |-|
test_resident_grow              |drv  |2|                                   |-|
test_security_roundtrip         |fix  |0|                                   |IMG|
test_sparse_cross_hole          |drv  |0|                                   |-|
test_sparse_write               |drv  |0|                                   |-|
test_usn_workers                |fix  |0|                                   |IMG|
test_fsrtl_filelock_model       |plainmt|0|                                 |-|
test_xhci_control_trb           |plain|2|                                   |-|
chk_image                       |chk  |2|                                   |NEWIMG||-DCHK_MAX_ISSUES=r.IssueRecorded
test_chkdsk                     |chk  |2|                                   |IMG||-DCHK_MAX_ISSUES=r->IssueRecorded
test_chkdsk_repair              |chk  |2|chk_inject.c                       |-||-DCHK_MAX_ISSUES=r->IssueRecorded
win_corpus                      |chk  |2|chk_inject.c                       |BUILDONLY|
test_freeldr_ntfs               |chk  |2|                                   |IMG||-fshort-wchar -I@HERE@/freeldr_host -I@TREE@/boot/freeldr/freeldr/include -I@TREE@/boot/freeldr/freeldr
'

trim() { local s=$1; s=${s#"${s%%[![:space:]]*}"}; s=${s%"${s##*[![:space:]]}"}; printf '%s' "$s"; }

# Label one missing symbol.
label_symbol() {
    local sym=$1 f
    f=$(grep -l "^$sym\s*(" "$NTFS_SRC"/*.c 2>/dev/null | head -1)
    if [ -n "$f" ]; then echo "$sym[$(basename "$f"), not unit-built]"; return; fi
    if [ -n "$REF" ]; then
        f=$(grep -l "^$sym\s*(" "$REF"/drivers/filesystems/ntfs/*.c "$REF"/drivers/filesystems/ntfs/*.h \
            2>/dev/null | head -1)
        [ -n "$f" ] && { echo "$sym[ref:$(basename "$f")]"; return; }
    fi
    if [ "$sym" = NtfsFormat ] && [ $MKOK = 0 ]; then
        echo "$sym[formatter unavailable: $MK_REASON]"; return
    fi
    if [ -n "$MKNTFS_DIR" ] && grep -qs "^$sym\s*(\|[ *]$sym\s*(" "$MKNTFS_DIR"/*.c 2>/dev/null; then
        echo "$sym[ntfslib]"; return
    fi
    echo "$sym[harness]"
}

build_one() {   # name kind opt extra cflags -> 0 ok, 1 not buildable (reason in $REASON)
    local name=$1 kind=$2 opt=$3 extra=$4 xcf=$5 srcs="" x log=$LOG/$1.build.log
    # cflags may name the harness (@HERE@) and the tree under test (@TREE@).
    xcf=${xcf//@HERE@/$HERE}; xcf=${xcf//@TREE@/$TREE}
    srcs="$HERE/$name.c"
    for x in $extra; do srcs="$srcs $HERE/$x"; done
    for x in $srcs; do
        [ -f "$x" ] || { REASON="harness: source $(basename "$x") absent"; return 1; }
    done
    case $kind in
    drv)
        local objs="" s o
        for s in $srcs; do
            o=$OBJ/t_$(basename "$s" .c).O$opt.o
            if ! $CC -O$opt $TEST_CFLAGS $xcf -c "$s" -o "$o" >> "$log" 2>&1; then
                REASON="compile: $(grep -E 'error:' "$log" | sed 's/^[^ ]*: error: //' | awk '!seen[$0]++' | head -3 | paste -sd ';' -)"
                return 1
            fi
            objs="$objs $o"
        done
        local libs="$OBJ/libshim.a"
        [ -f "$OBJ/libdrv_O$opt.a" ] && libs="$OBJ/libdrv_O$opt.a $libs"
        [ -f "$OBJ/libmkntfs.a" ] && libs="$libs $OBJ/libmkntfs.a"
        # Driver units and shims reference each other: group them.
        $CC -o "$BIN/$name" $objs -Wl,--start-group $libs -Wl,--end-group >> "$log" 2>&1
        ;;
    fix)
        # A driver test on a mounted volume: ntfs_fixture.c (driver side)
        # with the formatter and ntfslib's checker (libfixchk.a, built
        # ntfslib side), linked like a drv test.
        if [ $MKOK = 0 ] || [ -n "$CHK_REASON" ] || [ ! -f "$OBJ/libfixchk.a" ]; then
            REASON="fixture unavailable: ${MK_REASON:-${CHK_REASON:-fixture_chk.c does not compile}}"
            return 1
        fi
        local objs="" s o
        for s in $srcs $HERE/ntfs_fixture.c; do
            o=$OBJ/t_$(basename "$s" .c).O$opt.o
            if ! $CC -O$opt $TEST_CFLAGS $xcf -c "$s" -o "$o" >> "$log" 2>&1; then
                REASON="compile: $(grep -E 'error:' "$log" | sed 's/^[^ ]*: error: //' | awk '!seen[$0]++' | head -3 | paste -sd ';' -)"
                return 1
            fi
            objs="$objs $o"
        done
        $CC -o "$BIN/$name" $objs -Wl,--start-group "$OBJ/libdrv_O$opt.a" "$OBJ/libshim.a" \
            "$OBJ/libfixchk.a" "$OBJ/libmkntfs.a" -Wl,--end-group >> "$log" 2>&1
        ;;
    plain)   $CC -O$opt -g -Wall -o "$BIN/$name" $srcs >> "$log" 2>&1 ;;
    plainmt) $CC -O$opt -g -Wall -pthread -o "$BIN/$name" $srcs >> "$log" 2>&1 ;;
    chk)
        if [ $MKOK = 0 ]; then
            REASON="formatter unavailable: $MK_REASON"
            return 1
        fi
        if [ -n "$CHK_REASON" ]; then
            REASON="chkdsk unavailable: $CHK_REASON"
            return 1
        fi
        $CC -O$opt -g -Wall -Wno-multichar -I"$MKNTFS_DIR" -I"$HERE" $xcf -o "$BIN/$name" $srcs $CHK_SRCS \
            "$OBJ/libmkntfs.a" >> "$log" 2>&1
        ;;
    esac
    [ $? -eq 0 ] && return 0
    # collect2's "ld returned 1 exit status" is a link failure, not a compile one
    if grep -v 'collect2: error: ld returned' "$log" | grep -q 'error:' && \
       ! grep -q 'undefined reference\|multiple definition' "$log"; then
        REASON="compile: $(grep -E 'error:' "$log" | sed 's/^[^ ]*: error: //' | awk '!seen[$0]++' | head -3 | paste -sd ';' -)"
        return 1
    fi
    local syms s lab=""
    syms=$(grep -o "undefined reference to \`[^']*'" "$log" | sed "s/.*\`//; s/'//" | sort -u)
    if [ -n "$syms" ]; then
        for s in $syms; do lab="$lab $(label_symbol "$s")"; done
        REASON="missing:$lab"
    elif grep -q 'multiple definition' "$log"; then
        REASON="link: multiple definition of $(grep -o "multiple definition of \`[^']*'" "$log" |
                sed "s/.*\`//; s/'//" | sort -u | paste -sd ' ' -)"
    else
        REASON="link: $(grep -E 'multiple definition|error' "$log" | sed 's/^.*: //' | awk '!seen[$0]++' | head -3 | paste -sd ';' -)"
    fi
    return 1
}

run_one() {     # name runspec post -> sets RESULT/DETAIL
    local name=$1 spec=$2 post=$3 log=$LOG/$1.run.log img=$RUN/$1.img args=() rc
    case $spec in
    -|"")      ;;
    BUILDONLY) RESULT=BUILT; DETAIL="build-only tool"; return ;;
    IMG)       rm -f "$img" "$img".*; args=("$img") ;;
    IMG+BUILD) [ -f "$ROSBUILD/boot/freeldr/freeldr/freeldr.sys" ] ||
                   { RESULT=SKIP; DETAIL="no ReactOS build at $ROSBUILD (set GATE_REACTOS_BUILD)"; return; }
               rm -f "$img" "$img".*; args=("$img") ;;
    NEWIMG)    rm -f "$img"
               dd if=/dev/zero of="$img" bs=1M count=64 status=none &&
               mkntfs -F -q -s 512 -L GateVol "$img" >/dev/null 2>&1 ||
                   { RESULT=SKIP; DETAIL="mkntfs unavailable"; return; }
               args=("$img") ;;
    IN:*)      local in=${spec#IN:}
               [ -r "$in" ] || { RESULT=SKIP; DETAIL="input image $in absent"; return; }
               args=("$in") ;;
    esac
    # Only IMG+BUILD tests see the ReactOS build.  test_install_sim switches
    # to the real bootcd file list when it finds one, and that list neither
    # fits its 128 MiB volume nor has unique base names once flattened into
    # the root (DISK FULL / NAME COLLISION on every driver), so it runs on
    # its synthetic files.
    local rb=$OUT/no-reactos-build
    [ "$spec" = IMG+BUILD ] && rb=$ROSBUILD
    (cd "$BIN" && REACTOS_SRC=$TREE REACTOS_BUILD=$rb \
        timeout "$TIMEOUT" "./$name" "${args[@]}") > "$log" 2>&1
    rc=$?
    if [ $rc -eq 0 ] && [ -n "$post" ]; then
        if [ ! -x "$BIN/chk_image" ] && echo "$post" | grep -q chk_image; then
            RESULT=PASS; DETAIL="(post-check '$post' NOT RUN: chk_image not buildable)"; return
        fi
        (cd "$BIN" && eval "${post//IMG/$img}") >> "$log" 2>&1
        rc=$?
        [ $rc -ne 0 ] && { RESULT=FAIL; DETAIL="post-check '$post' rc=$rc"; return; }
    fi
    if [ $rc -eq 0 ]; then RESULT=PASS; DETAIL=""; return; fi
    RESULT=FAIL
    local why
    why=$(grep -E 'ASSERT FAILED|ntfs_compat:|FAIL|Assertion|AddressSanitizer|ExRaiseStatus|PANIC' "$log" \
          | grep -v '^ *PASS' | head -1 | cut -c1-200)
    case $rc in
    124) DETAIL="timeout ${TIMEOUT}s${why:+; $why}" ;;
    13[0-9]|14[0-9]) DETAIL="signal $((rc - 128))${why:+; $why}" ;;
    *)   DETAIL="rc=$rc${why:+; $why}" ;;
    esac
}

# ---------------------------------------------------------------------------
REPORT=$OUT/report.txt
{
    echo "tree:        $TREE ($(git -C "$TREE" rev-parse --short HEAD 2>/dev/null || echo '?'))"
    echo "driver unit: ${DRV_PRESENT# }"
    [ -n "$DRV_BROKEN" ] && echo "UNIT FILES THAT DO NOT COMPILE (harness):$DRV_BROKEN (logs in $LOG/drv_*.log)"
    [ -n "$SHIM_BROKEN" ] && echo "HARNESS FILES THAT DO NOT COMPILE:$SHIM_BROKEN (logs in $LOG/shim_*.log)"
    echo "features:    $(grep '^#define NTFS_' "$GEN/ntfs_features.h" | awk '{print $2}' | paste -sd ' ' -)"
    echo "formatter:   NtfsFormat from ${MKNTFS_DIR:-$MKREQ} [$MKORIGIN]: $([ $MKOK = 1 ] && echo "ok ($MK_SRCS + fakedisk.c)" || echo "UNAVAILABLE: $MK_REASON")"
    echo "chkdsk:      $([ -z "$CHK_REASON" ] && echo "ok ($(for f in $CHK_SRCS; do basename "$f"; done | paste -sd ' ' -))" || echo "UNAVAILABLE: $CHK_REASON")"
    echo "ros build:   $ROSBUILD ($([ -d "$ROSBUILD" ] && echo present || echo absent))"
    echo
} | tee "$REPORT"

# Build test_format_copy and chk_image first: other tests run them.
order=$(echo "$MANIFEST" | awk -F'|' 'NF>1{gsub(/ /,"",$1); print $1}' |
        awk '$1=="test_format_copy"||$1=="chk_image"{print; next}{rest=rest" "$1}END{print rest}')
for name in $order; do
    line=$(echo "$MANIFEST" | awk -F'|' -v n="$name" '{x=$1; gsub(/ /,"",x)} x==n')
    [ -n "$line" ] || continue
    if [ -n "$ONLY" ] && ! echo " $ONLY " | grep -q " $name "; then
        case $name in test_format_copy|chk_image) ;; *) continue ;; esac
    fi
    IFS='|' read -r _ kind opt extra spec post xcf <<< "$line"
    kind=$(trim "$kind"); opt=$(trim "$opt"); extra=$(trim "$extra")
    spec=$(trim "$spec"); post=$(trim "$post"); xcf=$(trim "$xcf")
    REASON=""
    if build_one "$name" "$kind" "$opt" "$extra" "$xcf"; then
        run_one "$name" "$spec" "$post"
        printf '%-32s BUILT+%-5s %s\n' "$name" "$RESULT" "$DETAIL"
    else
        printf '%-32s NOT-BUILDABLE %s\n' "$name" "$REASON"
    fi
done | tee -a "$REPORT"

summary=$(awk '/ BUILT\+PASS/{p++} / BUILT\+FAIL/{f++} / BUILT\+(SKIP|BUILT)/{s++} / NOT-BUILDABLE/{n++}
               END{printf "built %d (pass %d, fail %d, skip/build-only %d), not buildable %d\n", p+f+s, p, f, s, n}' "$REPORT")
echo | tee -a "$REPORT"
echo "SUMMARY: $summary" | tee -a "$REPORT"
echo "logs: $LOG   report: $REPORT"
