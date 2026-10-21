/*
 * LZNT1 decoding as the NTFS driver does it.
 *
 * ntfs-port decodes a compressed unit with the kernel's RtlDecompressBuffer
 * (sdk/lib/rtl/compress.c, built into the harness as the driver links it)
 * and zero-fills the unit past what the data decodes to (NtfsReadUnit).
 * The documented LZNT1 block headers / token encodings are fed both to that
 * codec directly and, stored on disk as the data of a compressed unit, to
 * the driver's read path (IRP_MJ_READ on a volume formatted by ntfslib's
 * NtfsFormat and mounted by the driver):
 *
 *   - single-block literal copy          (kUnit1Compressed -> "ROS!ROS!")
 *   - single-block back-reference        (kUnit0Compressed -> "WineWineWine")
 *   - stored (uncompressed) chunk        (header bit 15 clear -> verbatim)
 *   - end-of-unit marker                 (a zero header ends the data)
 *   - empty unit                         (a zero header alone: all zeros)
 *   - output past the last decoded byte is zero (end-of-unit padding)
 *   - malformed blocks (body past the input, truncated back-reference
 *     token): the codec reports STATUS_BAD_COMPRESSION_BUFFER without
 *     writing past its output, and the read fails instead of returning
 *     data.
 */
#include "compress_common.h"

NTSTATUS NTAPI RtlDecompressBuffer(USHORT CompressionFormat, PUCHAR UncompressedBuffer,
                                   ULONG UncompressedBufferSize, PUCHAR CompressedBuffer,
                                   ULONG CompressedBufferSize, PULONG FinalUncompressedSize);

static int g_failures = 0;
#define EXPECT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        g_failures++; \
    } \
} while (0)

static const UCHAR kUnit0Compressed[] = { 0x06, 0xB0, 0x10, 'W', 'i', 'n', 'e', 0x05, 0x30 };
static const char kUnit0Logical[] = "WineWineWine";
static const UCHAR kUnit1Compressed[] = { 0x08, 0xB0, 0x00, 'R', 'O', 'S', '!', 'R', 'O', 'S', '!' };
static const char kUnit1Logical[] = "ROS!ROS!";
/* A stored (uncompressed) chunk: header bit 15 clear, body = 12 bytes. */
static const UCHAR kUncompressedBlock[] = {
    0x0B, 0x30, 'H', 'e', 'l', 'l', 'o', ',', ' ', 'N', 'T', 'F', 'S', '!'
};
static const UCHAR kMalformedOverrun[] = { 0xFF, 0xBF, 0x00 };
static const UCHAR kMalformedBackref[] = { 0x05, 0xB0, 0x10, 'A', 'B', 'C', 'D', 0x00 };
static const UCHAR kEmpty[] = { 0x00, 0x00 };

static NTFS_FIXTURE Fix;
static LONGLONG UnitLcn;
static ULONG Cluster;

/* ---- the codec ------------------------------------------------------ */

static void
TestCodec(void)
{
    UCHAR Out[64], In[16];
    ULONG Final;
    NTSTATUS Status;

    memset(Out, 0xAB, sizeof(Out));
    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, sizeof(Out), (PUCHAR)kUnit1Compressed,
                                 sizeof(kUnit1Compressed), &Final);
    EXPECT(Status == STATUS_SUCCESS && Final == sizeof(kUnit1Logical) - 1 &&
           !memcmp(Out, kUnit1Logical, Final), "codec: literal block");

    memset(Out, 0xCD, sizeof(Out));
    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, sizeof(Out), (PUCHAR)kUnit0Compressed,
                                 sizeof(kUnit0Compressed), &Final);
    EXPECT(Status == STATUS_SUCCESS && Final == sizeof(kUnit0Logical) - 1 &&
           !memcmp(Out, kUnit0Logical, Final), "codec: back-reference block");

    memset(Out, 0xEF, sizeof(Out));
    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, sizeof(Out), (PUCHAR)kUncompressedBlock,
                                 sizeof(kUncompressedBlock), &Final);
    EXPECT(Status == STATUS_SUCCESS && Final == 12 && !memcmp(Out, "Hello, NTFS!", 12), "codec: stored chunk");

    memcpy(In, kUnit1Compressed, sizeof(kUnit1Compressed));
    In[sizeof(kUnit1Compressed)] = 0;
    In[sizeof(kUnit1Compressed) + 1] = 0;
    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, sizeof(Out), In,
                                 sizeof(kUnit1Compressed) + 2, &Final);
    EXPECT(Status == STATUS_SUCCESS && Final == sizeof(kUnit1Logical) - 1,
           "codec: end marker counts only the live block");

    memset(Out, 0x99, sizeof(Out));
    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, 32, (PUCHAR)kMalformedOverrun,
                                 sizeof(kMalformedOverrun), &Final);
    EXPECT(Status == STATUS_BAD_COMPRESSION_BUFFER, "codec: body past the input");
    EXPECT(Out[32] == 0x99 && Out[63] == 0x99, "codec: nothing written past the output");

    Status = RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Out, 32, (PUCHAR)kMalformedBackref,
                                 sizeof(kMalformedBackref), &Final);
    EXPECT(Status == STATUS_BAD_COMPRESSION_BUFFER, "codec: truncated back-reference token");
}

/* ---- the driver's read path ----------------------------------------- */

/* Puts Data at the start of the one cluster of unit 0 (the rest of the
 * cluster zero), remounts, and reads the first Length bytes of the file. */
static NTSTATUS
ReadUnitWith(const UCHAR *Data, ULONG DataLength, PUCHAR Out, ULONG Length, PULONG_PTR Done)
{
    PUCHAR Buf = calloc(1, Cluster);
    PFILE_OBJECT F;
    NTSTATUS Status;

    memcpy(Buf, Data, DataLength);
    Status = NtfsFixtureDismount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWriteRaw(&Fix, UnitLcn * Cluster, Buf, Cluster);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureMount(&Fix);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureOpen(&Fix, L"\\z", FILE_NON_DIRECTORY_FILE, &F);
    if (NT_SUCCESS(Status))
    {
        Status = NtfsFixtureRead(&Fix, F, 0, Out, Length, FALSE, Done);
        NtfsFixtureClose(&Fix, F);
    }
    free(Buf);
    return Status;
}

static int
AllZero(const UCHAR *P, ULONG N)
{
    while (N--)
        if (*P++)
            return 0;
    return 1;
}

static void
TestReadPath(void)
{
    UCHAR Out[64];
    ULONG_PTR Done;
    NTSTATUS Status;

    memset(Out, 0xAB, sizeof(Out));
    Status = ReadUnitWith(kUnit1Compressed, sizeof(kUnit1Compressed), Out, sizeof(Out), &Done);
    EXPECT(Status == STATUS_SUCCESS && Done == sizeof(Out), "read: literal block");
    EXPECT(!memcmp(Out, kUnit1Logical, sizeof(kUnit1Logical) - 1), "read: literal payload");
    EXPECT(AllZero(Out + sizeof(kUnit1Logical) - 1, sizeof(Out) - (sizeof(kUnit1Logical) - 1)),
           "read: literal tail zero-padded");

    memset(Out, 0xCD, sizeof(Out));
    Status = ReadUnitWith(kUnit0Compressed, sizeof(kUnit0Compressed), Out, sizeof(Out), &Done);
    EXPECT(Status == STATUS_SUCCESS && !memcmp(Out, kUnit0Logical, sizeof(kUnit0Logical) - 1),
           "read: back-reference payload 'WineWineWine'");
    EXPECT(AllZero(Out + sizeof(kUnit0Logical) - 1, sizeof(Out) - (sizeof(kUnit0Logical) - 1)),
           "read: back-reference tail zero-padded");

    /* A stored chunk: taken verbatim. */
    memset(Out, 0xEF, sizeof(Out));
    Status = ReadUnitWith(kUncompressedBlock, sizeof(kUncompressedBlock), Out, sizeof(Out), &Done);
    EXPECT(Status == STATUS_SUCCESS && !memcmp(Out, "Hello, NTFS!", 12) && AllZero(Out + 12, sizeof(Out) - 12),
           "read: stored chunk verbatim");

    memset(Out, 0x33, sizeof(Out));
    Status = ReadUnitWith(kEmpty, sizeof(kEmpty), Out, sizeof(Out), &Done);
    EXPECT(Status == STATUS_SUCCESS && AllZero(Out, sizeof(Out)), "read: empty unit is zeros");

    Status = ReadUnitWith(kMalformedOverrun, sizeof(kMalformedOverrun), Out, sizeof(Out), &Done);
    EXPECT(!NT_SUCCESS(Status), "read: body past the input fails");
    Status = ReadUnitWith(kMalformedBackref, sizeof(kMalformedBackref), Out, sizeof(Out), &Done);
    EXPECT(!NT_SUCCESS(Status), "read: truncated back-reference fails");
}

int main(int argc, char **argv)
{
    const char *Img = argc > 1 ? argv[1] : "/tmp/test_lznt1_codec.img";
    static UCHAR Fill[8192];
    FILE_END_OF_FILE_INFORMATION Eof;
    PFILE_OBJECT F;
    ULONG_PTR Done;
    ULONG Clusters = 0, c;
    NTSTATUS Status;

    TestCodec();

    if (NtfsFixtureFormat(Img, 32ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, Img, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not initialize the volume\n");
        return 1;
    }
    Cluster = Fix.Vcb->NtfsInfo.BytesPerCluster;
    /* A compressed file whose unit 0 is stored in one cluster. */
    memset(Fill, 'X', sizeof(Fill));
    Eof.EndOfFile.QuadPart = 64;
    Status = CcCreateCompressed(&Fix, L"\\z", &F);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureWrite(&Fix, F, 0, Fill, sizeof(Fill), FALSE, &Done);
    if (NT_SUCCESS(Status))
        Status = NtfsFixtureSetInformation(&Fix, F, FileEndOfFileInformation, &Eof, sizeof(Eof), NULL, FALSE);
    if (NT_SUCCESS(Status))
        Status = CcDataLayout(&Fix, F, 0, NULL, NULL, &UnitLcn, NULL);
    for (c = 0; NT_SUCCESS(Status) && c < 16; c++)
    {
        LONGLONG Lcn;
        CcDataLayout(&Fix, F, c, NULL, NULL, &Lcn, NULL);
        Clusters += Lcn >= 0;
    }
    if (!NT_SUCCESS(Status) || UnitLcn < 0 || Clusters != 1)
    {
        fprintf(stderr, "FAIL: no one-cluster compressed unit (0x%x, %u clusters)\n", (unsigned)Status, Clusters);
        return 1;
    }
    NtfsFixtureClose(&Fix, F);

    TestReadPath();

    NtfsFixtureDismount(&Fix);
    NtfsFixtureDetach(&Fix);
    if (g_failures == 0)
    {
        printf("PASS: LZNT1 decoding (codec and NTFS read path, all vectors)\n");
        return 0;
    }
    fprintf(stderr, "FAIL: %d assertion(s) failed\n", g_failures);
    return 1;
}
