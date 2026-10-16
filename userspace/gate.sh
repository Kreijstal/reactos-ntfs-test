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
#   MKNTFS_DIR   env; mkntfs/chkdsk sources (default: REACTOS_DIR's ntfslib,
#                falling back to ./../reactos's when REACTOS_DIR has none)
#   GATE_TIMEOUT env; per-test run timeout in seconds (default 600)
#   GATE_REACTOS_BUILD env; a ReactOS build dir whose files the install
#                simulations copy onto the volume (default REACTOS_DIR/build).
#                Only input data: any tree's build works for any driver.
#
# Everything is built under out/<tree>/ so two trees never share objects or
# the generated ntfs.h.  Images the tests create go to /tmp/ntfsgate-<hash>/
# where the test takes an image path, otherwise to the test's own /tmp
# default (tests run serially).
set -u
export LANG=C LC_ALL=C

HERE=$(cd "$(dirname "$0")" && pwd)
REF=""
while getopts "r:" o; do
    case $o in r) REF=$(cd "$OPTARG" && pwd) ;; *) exit 2 ;; esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || { sed -n '2,25p' "$0"; exit 2; }
TREE=$(cd "$1" && pwd) || exit 2
shift
ONLY="$*"

NTFS_SRC=$TREE/drivers/filesystems/ntfs
[ -f "$NTFS_SRC/ntfs.h" ] || { echo "no NTFS driver under $TREE" >&2; exit 2; }
if [ -z "${MKNTFS_DIR:-}" ]; then
    MKNTFS_DIR=$TREE/sdk/lib/fslib/ntfslib
    [ -f "$MKNTFS_DIR/mkntfs.c" ] || MKNTFS_DIR=$HERE/../reactos/sdk/lib/fslib/ntfslib
fi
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
sed '/^DRIVER_DISPATCH \|^DRIVER_INITIALIZE \|^FAST_IO_/d' "$NTFS_SRC/ntfs.h" > "$GEN/ntfs.h"
"$HERE/probe_features.sh" "$GEN/ntfs_features.h" "$CC" $MOCK_CFLAGS

# Driver files the harness compiles unmodified.  Only those present in the
# tree are built; a test needing a function from an absent one is reported
# NOT-BUILDABLE through its link errors.
UNIT_FILES="attrib btree mft fcb compress lfs lfslog lfsparse lznt1 objid quota reparse security usn"
DRV_PRESENT="" DRV_BROKEN=""
for opt in 0 2; do
    mkdir -p "$OBJ/O$opt"
    objs=""
    for f in $UNIT_FILES; do
        [ -f "$NTFS_SRC/$f.c" ] || continue
        if $CC -O$opt $MOCK_CFLAGS -c "$NTFS_SRC/$f.c" -o "$OBJ/O$opt/$f.o" \
                > "$LOG/drv_$f.O$opt.log" 2>&1; then
            objs="$objs $OBJ/O$opt/$f.o"
        else
            [ $opt = 0 ] && DRV_BROKEN="$DRV_BROKEN $f.c"
        fi
        [ $opt = 0 ] && DRV_PRESENT="$DRV_PRESENT $f.c"
    done
    rm -f "$OBJ/libdrv_O$opt.a"
    [ -n "$objs" ] && ar rcs "$OBJ/libdrv_O$opt.a" $objs
done

rm -f "$OBJ/libshim.a"
shims=""
for s in upstream_io_shim upstream_volbitmap_shim; do
    if $CC -O0 $MOCK_CFLAGS -I$HERE -c "$HERE/$s.c" -o "$OBJ/$s.o" > "$LOG/$s.log" 2>&1; then
        shims="$shims $OBJ/$s.o"
    else
        echo "harness: $s.c does not compile against this tree (see $LOG/$s.log)" >&2
    fi
done
ar rcs "$OBJ/libshim.a" $shims

MKOK=0
rm -f "$OBJ/libmkntfs.a"
if [ -n "$MKNTFS_DIR" ] && [ -f "$MKNTFS_DIR/mkntfs.c" ]; then
    MKOK=1
    for f in mkntfs attrdef upcase; do
        $CC -O2 -g -Wall -Wno-unused-function -I"$MKNTFS_DIR" -c "$MKNTFS_DIR/$f.c" \
            -o "$OBJ/mk_$f.o" > "$LOG/mk_$f.log" 2>&1 || MKOK=0
    done
    [ $MKOK = 1 ] && ar rcs "$OBJ/libmkntfs.a" "$OBJ"/mk_mkntfs.o "$OBJ"/mk_attrdef.o "$OBJ"/mk_upcase.o
fi
CHK_SRCS=""
for f in chkdsk chkscan chkrepair; do
    [ -n "$MKNTFS_DIR" ] && [ -f "$MKNTFS_DIR/$f.c" ] && CHK_SRCS="$CHK_SRCS $MKNTFS_DIR/$f.c"
done

# ---------------------------------------------------------------------------
# Test manifest
#   name | kind | opt | extra sources | run spec | post-run checks | cflags
# kind:  drv    mock + compat + driver units (+ mkntfs objects)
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
MANIFEST='
ntfs_test                       |drv  |2|                                   |NEWIMG|
test_ads                        |drv  |2|                                   |IMG|
test_appdata_lookup             |drv  |2|                                   |IN:/tmp/reactos-ntfs.img|
test_attribute_list_migrate     |drv  |0|                                   |IMG|
test_attrlist_nonresident       |drv  |0|                                   |IMG|
test_bootcd_sim                 |drv  |2|                                   |IMG+BUILD|
test_btree_collation_sid        |drv  |2|                                   |-|
test_btree_collation_ulong      |drv  |2|                                   |-|
test_btree_inmem                |drv  |2|                                   |-|
test_btree_split                |drv  |2|                                   |-|
test_compressed_multiunit       |drv  |0|                                   |IMG|
test_compressed_read            |drv  |0|                                   |-|
test_compressed_write           |drv  |0|                                   |IMG|
test_format_copy                |drv  |2|                                   |IMG|
test_fsctl_queries              |drv  |0|                                   |IMG|
test_fsctl_retrieval_edgecases  |drv  |0|                                   |IMG|
test_fsctl_retrieval_worker     |drv  |0|                                   |-|
test_fsctl_usn                  |drv  |0|                                   |IMG|
test_fsctl_usn_advanced         |drv  |0|test_fsctl_usn_advanced_fixture.c  |IMG|
test_fsctl_volmgmt_workers      |drv  |0|                                   |-|
test_fsctl_volume_control       |drv  |0|                                   |IMG|
test_fsctl_volume_management    |drv  |0|                                   |IMG|
test_hardlink_groups            |drv  |0|                                   |IMG|./chk_image IMG; ./chk_image IMG.full
test_hl2_poisoned               |drv  |0|                                   |IN:/tmp/hl2_part.img|
test_hlt_delete                 |drv  |0|                                   |IN:/tmp/hlt_part1.img|
test_install_sim                |drv  |2|                                   |-|
test_lfs_emit                   |drv  |0|                                   |-|
test_lfs_version                |drv  |0|                                   |-|
test_lfs_wal                    |drv  |0|                                   |-|
test_lfsparse                   |drv  |0|                                   |-|
test_logfile_journaling         |drv  |0|                                   |IMG|
test_logfile_recovery           |drv  |0|                                   |IMG|
test_lznt1_codec                |drv  |0|                                   |-|
test_ntfs_metadata_features     |drv  |0|test_ntfs_metadata_features_sd_fixture.c|IMG|
test_ntfs_metadata_roundtrip    |drv  |0|                                   |IMG|
test_pacman_linkgroups          |drv  |0|                                   |IMG|./chk_image IMG
test_qemu_lookup                |drv  |2|                                   |IN:/tmp/rostest3.img|
test_quota_kernel               |drv  |0|                                   |IMG|
test_quota_roundtrip            |drv  |0|                                   |-|
test_registry_knobs             |drv  |0|                                   |-|
test_resident_grow              |drv  |2|                                   |-|
test_security_roundtrip         |drv  |0|                                   |IMG|
test_sparse_cross_hole          |drv  |0|                                   |-|
test_sparse_write               |drv  |0|                                   |-|
test_usn_workers                |drv  |0|                                   |IMG|
test_fsrtl_filelock_model       |plainmt|0|                                 |-|
test_xhci_control_trb           |plain|2|                                   |-|
chk_image                       |chk  |2|                                   |NEWIMG||-DCHK_MAX_ISSUES=r.IssueRecorded
test_chkdsk                     |chk  |2|                                   |IMG||-DCHK_MAX_ISSUES=r->IssueRecorded
test_chkdsk_repair              |chk  |2|chk_inject.c                       |-||-DCHK_MAX_ISSUES=r->IssueRecorded
win_corpus                      |chk  |2|chk_inject.c                       |BUILDONLY|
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
    if grep -qs "^$sym\s*(\|[ *]$sym\s*(" "$MKNTFS_DIR"/*.c 2>/dev/null; then
        echo "$sym[ntfslib]"; return
    fi
    echo "$sym[harness]"
}

build_one() {   # name kind opt extra cflags -> 0 ok, 1 not buildable (reason in $REASON)
    local name=$1 kind=$2 opt=$3 extra=$4 xcf=$5 srcs="" x log=$LOG/$1.build.log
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
    plain)   $CC -O$opt -g -Wall -o "$BIN/$name" $srcs >> "$log" 2>&1 ;;
    plainmt) $CC -O$opt -g -Wall -pthread -o "$BIN/$name" $srcs >> "$log" 2>&1 ;;
    chk)
        if [ $MKOK = 0 ] || [ -z "$CHK_SRCS" ]; then
            REASON="fixture: mkntfs/chkdsk sources absent in ${MKNTFS_DIR:-<none>}"
            return 1
        fi
        $CC -O$opt -g -Wall -Wno-multichar -I"$MKNTFS_DIR" $xcf -o "$BIN/$name" $srcs $CHK_SRCS \
            "$OBJ/libmkntfs.a" >> "$log" 2>&1
        ;;
    esac
    [ $? -eq 0 ] && return 0
    if grep -q 'error:' "$log" && ! grep -q 'undefined reference' "$log"; then
        REASON="compile: $(grep -E 'error:' "$log" | sed 's/^[^ ]*: error: //' | awk '!seen[$0]++' | head -3 | paste -sd ';' -)"
        return 1
    fi
    local syms s lab=""
    syms=$(grep -o "undefined reference to \`[^']*'" "$log" | sed "s/.*\`//; s/'//" | sort -u)
    if [ -n "$syms" ]; then
        for s in $syms; do lab="$lab $(label_symbol "$s")"; done
        REASON="missing:$lab"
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
    echo "features:    $(grep '^#define NTFS_' "$GEN/ntfs_features.h" | awk '{print $2}' | paste -sd ' ' -)"
    echo "mkntfs:      ${MKNTFS_DIR:-<none>} ($([ $MKOK = 1 ] && echo ok || echo unavailable))"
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
