/*
 * Userspace regression for NTFS compressed unnamed-$DATA handling.
 *
 * It fixes one exact compressed stream on disk and asserts the logical data
 * the NTFS implementation must expose for it; then it writes the same
 * logical payload through the driver and requires it stored as a compressed
 * unit that decodes to that payload, deterministically.
 *
 * The stream is a valid single-chunk LZNT1 sequence that expands to
 * "WineWineWine", from ReactOS's ntdll LZNT1 tests (RtlCompressBuffer's
 * output for that input), stored as a unit of one cluster plus a hole.
 *
 * The volume is formatted by ntfslib's NtfsFormat and mounted by the
 * driver; the file is made compressed with FSCTL_SET_COMPRESSION, read and
 * written with IRP_MJ_READ / IRP_MJ_WRITE.
 */
#include "compress_common.h"

NTSTATUS NTAPI RtlDecompressBuffer(USHORT CompressionFormat, PUCHAR UncompressedBuffer,
                                   ULONG UncompressedBufferSize, PUCHAR CompressedBuffer,
                                   ULONG CompressedBufferSize, PULONG FinalUncompressedSize);

static const UCHAR kCompressedUnit[] = { 0x06, 0xB0, 0x10, 'W', 'i', 'n', 'e', 0x05, 0x30 };
static const UCHAR kExpectedLogical[] = "WineWineWine";

static NTFS_FIXTURE Fix;

int
main(int argc, char **argv)
{
    const char *ImagePath = argc > 1 ? argv[1] : "/tmp/test_compressed_write.img";
    UCHAR ReadBack[sizeof(kExpectedLogical) - 1], Cluster[4096];
    PFILE_OBJECT F;
    ULONG_PTR Done;
    LONGLONG Lcn, Eof;
    USHORT Flags;
    UCHAR Unit;
    ULONG BytesPerCluster;
    NTSTATUS Status;

    if (NtfsFixtureFormat(ImagePath, 32ULL << 20, 512, 4096, NULL) != 0 ||
        !NT_SUCCESS(NtfsFixtureAttach(&Fix, ImagePath, 0, 0, 512, FALSE, FALSE)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)))
    {
        fprintf(stderr, "FAIL: could not initialize compressed-write fixture\n");
        return 1;
    }
    BytesPerCluster = Fix.Vcb->NtfsInfo.BytesPerCluster;

    /* A compressed file whose first unit the driver stores compressed. */
    Status = CcCreateCompressed(&Fix, L"\\c.bin", &F);
    if (!NT_SUCCESS(Status))
    {
        fprintf(stderr, "FAIL: could not create a compressed file 0x%x\n", (unsigned)Status);
        return 1;
    }
    /* Non-resident (8 KiB written), then cut to the 12 bytes of the
     * payload: NTFS never takes a stream back to resident. */
    {
        static UCHAR Fill[8192];
        FILE_END_OF_FILE_INFORMATION EofInfo;

        memset(Fill, 'X', sizeof(Fill));
        Status = NtfsFixtureWrite(&Fix, F, 0, Fill, sizeof(Fill), FALSE, &Done);
        if (NT_SUCCESS(Status) && Done != sizeof(Fill))
            Status = STATUS_UNSUCCESSFUL;
        EofInfo.EndOfFile.QuadPart = sizeof(kExpectedLogical) - 1;
        if (NT_SUCCESS(Status))
            Status = NtfsFixtureSetInformation(&Fix, F, FileEndOfFileInformation, &EofInfo,
                                               sizeof(EofInfo), NULL, FALSE);
        if (!NT_SUCCESS(Status))
        {
            fprintf(stderr, "FAIL: seeding write 0x%x\n", (unsigned)Status);
            return 1;
        }
    }
    Status = CcDataLayout(&Fix, F, 0, &Flags, &Unit, &Lcn, NULL);
    if (!NT_SUCCESS(Status) || Lcn < 0)
    {
        fprintf(stderr, "FAIL: no cluster behind the compressed unit (0x%x, lcn %lld)\n",
                (unsigned)Status, (long long)Lcn);
        return 1;
    }

    /* Fix the exact stream on disk: the hardcoded LZNT1 chunk, then the
     * terminating zero header. */
    memset(Cluster, 0, sizeof(Cluster));
    memcpy(Cluster, kCompressedUnit, sizeof(kCompressedUnit));
    NtfsFixtureClose(&Fix, F);
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) ||
        !NT_SUCCESS(NtfsFixtureWriteRaw(&Fix, Lcn * BytesPerCluster, Cluster, BytesPerCluster)) ||
        !NT_SUCCESS(NtfsFixtureMount(&Fix)) ||
        !NT_SUCCESS(NtfsFixtureOpen(&Fix, L"\\c.bin", FILE_NON_DIRECTORY_FILE, &F)))
    {
        fprintf(stderr, "FAIL: could not seed hardcoded compressed stream\n");
        return 1;
    }

    memset(ReadBack, 0, sizeof(ReadBack));
    Status = NtfsFixtureRead(&Fix, F, 0, ReadBack, sizeof(ReadBack), FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != sizeof(ReadBack))
    {
        fprintf(stderr, "FAIL: read(pre-write) 0x%x returned %lu\n", (unsigned)Status, (unsigned long)Done);
        return 1;
    }
    if (!ExpectEqual(ReadBack, kExpectedLogical, sizeof(ReadBack), "logical decompression of hardcoded stream"))
        return 1;

    /* The same logical payload, written through the driver. */
    Status = NtfsFixtureWrite(&Fix, F, 0, kExpectedLogical, sizeof(kExpectedLogical) - 1, FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != sizeof(kExpectedLogical) - 1)
    {
        fprintf(stderr, "FAIL: write(compressed) returned 0x%x, expected success\n", (unsigned)Status);
        return 1;
    }
    Status = CcDataLayout(&Fix, F, 0, &Flags, &Unit, &Lcn, NULL);
    if (!NT_SUCCESS(Status) || !(Flags & NTFS_ATTR_COMPRESSION_MASK) || Unit == 0)
    {
        fprintf(stderr, "FAIL: $DATA no longer looks compressed after write\n");
        return 1;
    }
    memset(ReadBack, 0, sizeof(ReadBack));
    Status = NtfsFixtureRead(&Fix, F, 0, ReadBack, sizeof(ReadBack), FALSE, &Done);
    if (!NT_SUCCESS(Status) || Done != sizeof(ReadBack) ||
        !ExpectEqual(ReadBack, kExpectedLogical, sizeof(ReadBack), "logical readback after compressed write"))
        return 1;
    /* The rewrite is stored compressed: one cluster, then a hole, holding an
     * LZNT1 stream that decodes (with the codec, independently of the
     * driver's read path) to the payload followed by zeros.  The exact bytes
     * depend on how much of the unit's last 4 KiB chunk the writer
     * compresses (the driver compresses the whole chunk, zeros past the end
     * included), so they are not compared with the seeded stream; a second
     * identical rewrite must however give identical bytes. */
    {
        static UCHAR Again[4096], Decoded[4096];
        LONGLONG Hole;
        ULONG Final = 0;

        CcDataLayout(&Fix, F, 1, NULL, NULL, &Hole, NULL);
        if (Lcn < 0 || Hole != -1 ||
            !NT_SUCCESS(NtfsFixtureReadRaw(&Fix, Lcn * BytesPerCluster, Cluster, BytesPerCluster)))
        {
            fprintf(stderr, "FAIL: rewrite not stored as a compressed unit (lcn %lld, vcn 1 %lld)\n",
                    (long long)Lcn, (long long)Hole);
            return 1;
        }
        if (!NT_SUCCESS(RtlDecompressBuffer(COMPRESSION_FORMAT_LZNT1, Decoded, sizeof(Decoded), Cluster,
                                            BytesPerCluster, &Final)) ||
            Final < sizeof(kExpectedLogical) - 1 ||
            !ExpectEqual(Decoded, kExpectedLogical, sizeof(kExpectedLogical) - 1, "raw unit decodes to the payload"))
            return 1;
        Status = NtfsFixtureWrite(&Fix, F, 0, kExpectedLogical, sizeof(kExpectedLogical) - 1, FALSE, &Done);
        CcDataLayout(&Fix, F, 0, NULL, NULL, &Lcn, NULL);
        if (!NT_SUCCESS(Status) || Lcn < 0 ||
            !NT_SUCCESS(NtfsFixtureReadRaw(&Fix, Lcn * BytesPerCluster, Again, BytesPerCluster)) ||
            !ExpectEqual(Again, Cluster, BytesPerCluster, "second identical rewrite"))
            return 1;
    }
    if (!NT_SUCCESS(CcEndOfFile(&Fix, F, &Eof)) || Eof != (LONGLONG)(sizeof(kExpectedLogical) - 1))
    {
        fprintf(stderr, "FAIL: file size was not kept by the compressed write\n");
        return 1;
    }
    NtfsFixtureClose(&Fix, F);
    if (!NT_SUCCESS(NtfsFixtureDismount(&Fix)) || NtfsFixtureCheck(&Fix, "after compressed write") != 0)
    {
        fprintf(stderr, "FAIL: volume inconsistent after compressed write\n");
        return 1;
    }
    NtfsFixtureDetach(&Fix);
    printf("PASS: hardcoded compressed unit decompressed and rewrote deterministically\n");
    return 0;
}
