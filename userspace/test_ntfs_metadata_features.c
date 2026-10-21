/*
 * Regression tests for NTFS metadata features that mature implementations
 * support and that we want parity coverage for:
 *   - security descriptors
 *   - extended attributes
 *   - reparse points
 *   - object IDs
 *   - quota metadata
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_fixture.h"

/* Shared with test_ntfs_metadata_features_sd_fixture.c, which implements
 * the fixture entry points over ntfs_fixture: a volume formatted by
 * ntfslib's NtfsFormat, mounted by the driver, every request sent through
 * the driver's dispatch routines. */
typedef struct _TEST_META_ENV
{
    NTFS_FIXTURE Fix;
    PFILE_OBJECT Volume;
    ULONGLONG FileRef;
} TEST_META_ENV;

extern VOID TestMetaTeardown(TEST_META_ENV *Env, int *rc);

extern NTSTATUS TestMetaInitFixture(const char *ImagePath, TEST_META_ENV *Env);
extern NTSTATUS TestMetaCreateFile(TEST_META_ENV *Env,
                                   const WCHAR *Name,
                                   ULONGLONG *FileRefOut);
extern NTSTATUS TestMetaSetSecurity(TEST_META_ENV *Env,
                                    ULONGLONG FileRef,
                                    const void *SecurityDescriptor,
                                    ULONG Length);
extern NTSTATUS TestMetaGetSecurity(TEST_META_ENV *Env,
                                    ULONGLONG FileRef,
                                    void *Buffer,
                                    ULONG BufferLength,
                                    ULONG *LengthOut);
extern NTSTATUS TestMetaSetEa(TEST_META_ENV *Env,
                              ULONGLONG FileRef,
                              const char *EaName,
                              const void *Value,
                              ULONG ValueLength);
extern NTSTATUS TestMetaGetEa(TEST_META_ENV *Env,
                              ULONGLONG FileRef,
                              const char *EaName,
                              void *Buffer,
                              ULONG BufferLength,
                              ULONG *LengthOut);
extern NTSTATUS TestMetaSetReparse(TEST_META_ENV *Env,
                                   ULONGLONG FileRef,
                                   ULONG Tag,
                                   const void *Data,
                                   ULONG DataLength);
extern NTSTATUS TestMetaGetReparse(TEST_META_ENV *Env,
                                   ULONGLONG FileRef,
                                   ULONG *TagOut,
                                   void *Buffer,
                                   ULONG BufferLength,
                                   ULONG *LengthOut);
extern NTSTATUS TestMetaSetObjectId(TEST_META_ENV *Env,
                                    ULONGLONG FileRef,
                                    const UCHAR ObjectId[16]);
extern NTSTATUS TestMetaGetObjectId(TEST_META_ENV *Env,
                                    ULONGLONG FileRef,
                                    UCHAR ObjectId[16]);
extern NTSTATUS TestMetaSetQuota(TEST_META_ENV *Env,
                                 ULONGLONG SidKey,
                                 ULONGLONG Limit,
                                 ULONGLONG Threshold);
extern NTSTATUS TestMetaGetQuota(TEST_META_ENV *Env,
                                 ULONGLONG SidKey,
                                 ULONGLONG *LimitOut,
                                 ULONGLONG *ThresholdOut);

static int
TestSecurity(TEST_META_ENV *Env)
{
    /* Self-relative, owner only: Administrators (S-1-5-32-544). */
    static const UCHAR kSd[] = { 0x01, 0x00, 0x00, 0x80, 0x14, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00,
                                 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
                                 0x20, 0x00, 0x00, 0x00, 0x20, 0x02, 0x00, 0x00 };
    UCHAR Buffer[64];
    ULONG Length = 0;

    if (!NT_SUCCESS(TestMetaSetSecurity(Env, Env->FileRef, kSd, sizeof(kSd))))
    {
        fprintf(stderr, "FAIL: could not set security descriptor\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaGetSecurity(Env, Env->FileRef, Buffer, sizeof(Buffer), &Length)) ||
        Length != sizeof(kSd) || memcmp(Buffer, kSd, sizeof(kSd)) != 0)
    {
        fprintf(stderr, "FAIL: security descriptor round-trip failed\n");
        return 1;
    }
    return 0;
}

static int
TestEa(TEST_META_ENV *Env)
{
    static const char kName[] = "user.comment";
    static const UCHAR kValue[] = "hello-ea";
    UCHAR Buffer[64];
    ULONG Length = 0;

    if (!NT_SUCCESS(TestMetaSetEa(Env, Env->FileRef, kName, kValue, sizeof(kValue) - 1)))
    {
        fprintf(stderr, "FAIL: could not set EA\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaGetEa(Env, Env->FileRef, kName, Buffer, sizeof(Buffer), &Length)) ||
        Length != sizeof(kValue) - 1 ||
        memcmp(Buffer, kValue, sizeof(kValue) - 1) != 0)
    {
        fprintf(stderr, "FAIL: EA round-trip failed\n");
        return 1;
    }
    return 0;
}

static int
TestReparse(TEST_META_ENV *Env)
{
    /* IO_REPARSE_TAG_SYMLINK data: relative link to "target" (substitute
     * and print name), the layout NTFS validates for that tag. */
    static const UCHAR kData[] = { 0x00, 0x00, 0x0C, 0x00, 0x0C, 0x00, 0x0C, 0x00,
                                   0x01, 0x00, 0x00, 0x00,
                                   't', 0, 'a', 0, 'r', 0, 'g', 0, 'e', 0, 't', 0,
                                   't', 0, 'a', 0, 'r', 0, 'g', 0, 'e', 0, 't', 0 };
    UCHAR Buffer[64];
    ULONG Length = 0, Tag = 0;

    if (!NT_SUCCESS(TestMetaSetReparse(Env, Env->FileRef, 0xA000000C, kData, sizeof(kData))))
    {
        fprintf(stderr, "FAIL: could not set reparse point\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaGetReparse(Env, Env->FileRef, &Tag, Buffer, sizeof(Buffer), &Length)) ||
        Tag != 0xA000000C || Length != sizeof(kData) || memcmp(Buffer, kData, sizeof(kData)) != 0)
    {
        fprintf(stderr, "FAIL: reparse-point round-trip failed\n");
        return 1;
    }
    return 0;
}

static int
TestObjectId(TEST_META_ENV *Env)
{
    static const UCHAR kObjectId[16] =
        { 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    UCHAR ObjectId[16];

    if (!NT_SUCCESS(TestMetaSetObjectId(Env, Env->FileRef, kObjectId)))
    {
        fprintf(stderr, "FAIL: could not set object ID\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaGetObjectId(Env, Env->FileRef, ObjectId)) ||
        memcmp(ObjectId, kObjectId, sizeof(kObjectId)) != 0)
    {
        fprintf(stderr, "FAIL: object-ID round-trip failed\n");
        return 1;
    }
    return 0;
}

static int
TestQuota(TEST_META_ENV *Env)
{
    ULONGLONG Limit = 0, Threshold = 0;

    if (!NT_SUCCESS(TestMetaSetQuota(Env, 1000, 1ULL << 20, 1ULL << 19)))
    {
        fprintf(stderr, "FAIL: could not set quota metadata\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaGetQuota(Env, 1000, &Limit, &Threshold)) ||
        Limit != (1ULL << 20) || Threshold != (1ULL << 19))
    {
        fprintf(stderr, "FAIL: quota round-trip failed\n");
        return 1;
    }
    return 0;
}

int
main(int argc, char **argv)
{
    TEST_META_ENV Env;
    const char *ImagePath;
    int rc = 1;

    ImagePath = (argc > 1) ? argv[1] : "/tmp/test_ntfs_metadata_features.img";
    memset(&Env, 0, sizeof(Env));

    if (!NT_SUCCESS(TestMetaInitFixture(ImagePath, &Env)))
    {
        fprintf(stderr, "FAIL: could not initialize metadata-feature fixture\n");
        return 1;
    }
    if (!NT_SUCCESS(TestMetaCreateFile(&Env, L"meta.bin", &Env.FileRef)))
    {
        fprintf(stderr, "FAIL: could not create metadata-feature test file\n");
        return 1;
    }

    if (TestSecurity(&Env) != 0)
        goto Cleanup;
    if (TestEa(&Env) != 0)
        goto Cleanup;
    if (TestReparse(&Env) != 0)
        goto Cleanup;
    if (TestObjectId(&Env) != 0)
        goto Cleanup;
    if (TestQuota(&Env) != 0)
        goto Cleanup;

    printf("PASS: NTFS security, EA, reparse, object-ID, and quota metadata behaved correctly\n");
    rc = 0;

Cleanup:
    TestMetaTeardown(&Env, &rc);
    return rc;
}
