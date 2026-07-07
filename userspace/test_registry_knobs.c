/*
 * Unit test for NtfsSanitizeRegistryUlong (ntfs.h) — the pure validation
 * helper behind the DriverEntry read of the documented Control\FileSystem
 * tuning knobs:
 *
 *   NtfsDisableLastAccessUpdate   default 0, valid 0..1
 *   NtfsDisable8dot3NameCreation  default 0, valid 0..1
 *   NtfsMftZoneReservation        default 1, valid 1..4
 *
 * Rules under test (Windows-2003 semantics):
 *   - absent value (Found == FALSE)        -> default
 *   - value below/above the valid range    -> default (fall back, do NOT
 *                                             saturate to the range edge)
 *   - in-range value                       -> passed through verbatim
 *
 * Header-only test: no driver sources linked, so the registry plumbing in
 * ntfs.c (ZwOpenKey/ZwQueryValueKey) stays kernel-only while the clamping
 * policy is verified here.
 */

#include <stdio.h>
#include <string.h>

#include "ntfs.h"

static int g_failures = 0;

#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

/* NtfsMftZoneReservation shape: default 1, range 1..4. */
static void TestMftZoneReservation(void)
{
    EXPECT(NtfsSanitizeRegistryUlong(FALSE, 0, 1, 1, 4) == 1,
           "absent zone value falls back to default 1");
    EXPECT(NtfsSanitizeRegistryUlong(FALSE, 3, 1, 1, 4) == 1,
           "raw value ignored when not found");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 1, 1, 1, 4) == 1,
           "zone 1 accepted");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 2, 1, 1, 4) == 2,
           "zone 2 accepted");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 4, 1, 1, 4) == 4,
           "zone 4 (upper edge) accepted");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 0, 1, 1, 4) == 1,
           "zone 0 (below range) falls back to default");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 5, 1, 1, 4) == 1,
           "zone 5 (above range) falls back to default, not clamped to 4");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 0xFFFFFFFFu, 1, 1, 4) == 1,
           "garbage DWORD falls back to default");
}

/* NtfsDisableLastAccessUpdate / NtfsDisable8dot3NameCreation shape:
 * default 0 (feature enabled), range 0..1. */
static void TestDisableKnobs(void)
{
    EXPECT(NtfsSanitizeRegistryUlong(FALSE, 0, 0, 0, 1) == 0,
           "absent disable knob defaults to 0 (feature enabled)");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 0, 0, 0, 1) == 0,
           "explicit 0 accepted");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 1, 0, 0, 1) == 1,
           "explicit 1 accepted");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 2, 0, 0, 1) == 0,
           "out-of-range 2 falls back to default 0");
    EXPECT(NtfsSanitizeRegistryUlong(TRUE, 0x80000000u, 0, 0, 1) == 0,
           "sign-bit garbage falls back to default 0");
}

int main(void)
{
    TestMftZoneReservation();
    TestDisableKnobs();

    if (g_failures == 0)
    {
        printf("PASS: NtfsSanitizeRegistryUlong "
               "(Control\\FileSystem knob validation)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
