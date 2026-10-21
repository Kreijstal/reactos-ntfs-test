#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define USBD_TRANSFER_DIRECTION 0x00000001u
#define SETUP_STAGE 2u
#define DATA_STAGE 3u
#define STATUS_STAGE 4u

typedef struct _USB_DEFAULT_PIPE_SETUP_PACKET {
    union {
        struct {
            uint8_t Recipient:2;
            uint8_t Reserved:3;
            uint8_t Type:2;
            uint8_t Dir:1;
        };
        uint8_t B;
    } bmRequestType;
    uint8_t bRequest;
    union {
        struct {
            uint8_t LowByte;
            uint8_t HiByte;
        };
        uint16_t W;
    } wValue;
    union {
        struct {
            uint8_t LowByte;
            uint8_t HiByte;
        };
        uint16_t W;
    } wIndex;
    uint16_t wLength;
} USB_DEFAULT_PIPE_SETUP_PACKET;

typedef struct _XHCI_TRB {
    uint32_t Word0;
    uint32_t Word1;
    uint32_t Word2;
    uint32_t Word3;
} XHCI_TRB;

static void
BuildControlTransferTrbs(const USB_DEFAULT_PIPE_SETUP_PACKET *SetupPacket,
                         uint64_t BufferPA,
                         uint32_t TransferLength,
                         uint32_t TransferFlags,
                         XHCI_TRB *SetupTrb,
                         XHCI_TRB *DataTrb,
                         XHCI_TRB *StatusTrb)
{
    int IsInTransfer;
    uint32_t TransferType;

    IsInTransfer = (TransferFlags & USBD_TRANSFER_DIRECTION) != 0;
    if (TransferLength == 0)
        TransferType = 0;
    else
        TransferType = IsInTransfer ? 3 : 2;

    memset(SetupTrb, 0, sizeof(*SetupTrb));
    SetupTrb->Word0 = SetupPacket->bmRequestType.B |
                      ((uint32_t)SetupPacket->bRequest << 8) |
                      ((uint32_t)SetupPacket->wValue.W << 16);
    SetupTrb->Word1 = SetupPacket->wIndex.W | ((uint32_t)SetupPacket->wLength << 16);
    SetupTrb->Word2 = 8;
    SetupTrb->Word3 = (SETUP_STAGE << 10) |
                      (1u << 6) |
                      (TransferType << 16) |
                      1;

    memset(DataTrb, 0, sizeof(*DataTrb));
    if (TransferLength > 0)
    {
        DataTrb->Word0 = (uint32_t)(BufferPA & 0xffffffffu);
        DataTrb->Word1 = (uint32_t)(BufferPA >> 32);
        DataTrb->Word2 = TransferLength;
        DataTrb->Word3 = (DATA_STAGE << 10) |
                         (IsInTransfer ? (1u << 16) : 0) |
                         1;
    }

    memset(StatusTrb, 0, sizeof(*StatusTrb));
    StatusTrb->Word3 = (STATUS_STAGE << 10) |
                       (TransferLength > 0 ?
                        (IsInTransfer ? 0 : (1u << 16)) :
                        (1u << 16)) |
                       (1u << 5) |
                       1;
}

static int
ExpectEqual(const char *Name, uint32_t Actual, uint32_t Expected)
{
    if (Actual == Expected)
        return 1;

    fprintf(stderr,
            "FAIL %s: actual=0x%08x expected=0x%08x\n",
            Name,
            Actual,
            Expected);
    return 0;
}

static int
TestDescriptorRead(void)
{
    USB_DEFAULT_PIPE_SETUP_PACKET Setup;
    XHCI_TRB SetupTrb, DataTrb, StatusTrb;

    memset(&Setup, 0, sizeof(Setup));
    Setup.bmRequestType.B = 0x80;
    Setup.bRequest = 0x06;
    Setup.wValue.W = 0x0100;
    Setup.wLength = 18;

    BuildControlTransferTrbs(&Setup,
                             0x123456789abcdef0ULL,
                             18,
                             USBD_TRANSFER_DIRECTION,
                             &SetupTrb,
                             &DataTrb,
                             &StatusTrb);

    return ExpectEqual("descriptor setup TRT IN",
                       (SetupTrb.Word3 >> 16) & 0x3,
                       3) &&
           ExpectEqual("descriptor setup type",
                       (SetupTrb.Word3 >> 10) & 0x3f,
                       SETUP_STAGE) &&
           ExpectEqual("descriptor data dir IN",
                       (DataTrb.Word3 >> 16) & 0x1,
                       1) &&
           ExpectEqual("descriptor status dir OUT",
                       (StatusTrb.Word3 >> 16) & 0x1,
                       0);
}

static int
TestControlWrite(void)
{
    USB_DEFAULT_PIPE_SETUP_PACKET Setup;
    XHCI_TRB SetupTrb, DataTrb, StatusTrb;

    memset(&Setup, 0, sizeof(Setup));
    Setup.bmRequestType.B = 0x00;
    Setup.bRequest = 0x09;
    Setup.wValue.W = 0x0001;
    Setup.wLength = 8;

    BuildControlTransferTrbs(&Setup,
                             0x1000,
                             8,
                             0,
                             &SetupTrb,
                             &DataTrb,
                             &StatusTrb);

    return ExpectEqual("write setup TRT OUT",
                       (SetupTrb.Word3 >> 16) & 0x3,
                       2) &&
           ExpectEqual("write data dir OUT",
                       (DataTrb.Word3 >> 16) & 0x1,
                       0) &&
           ExpectEqual("write status dir IN",
                       (StatusTrb.Word3 >> 16) & 0x1,
                       1);
}

static int
TestNoDataControl(void)
{
    USB_DEFAULT_PIPE_SETUP_PACKET Setup;
    XHCI_TRB SetupTrb, DataTrb, StatusTrb;

    memset(&Setup, 0, sizeof(Setup));
    Setup.bmRequestType.B = 0x00;
    Setup.bRequest = 0x05;
    Setup.wValue.W = 0x0004;
    Setup.wLength = 0;

    BuildControlTransferTrbs(&Setup,
                             0,
                             0,
                             0,
                             &SetupTrb,
                             &DataTrb,
                             &StatusTrb);

    return ExpectEqual("no-data setup TRT",
                       (SetupTrb.Word3 >> 16) & 0x3,
                       0) &&
           ExpectEqual("no-data data trb omitted",
                       DataTrb.Word3,
                       0) &&
           ExpectEqual("no-data status dir IN",
                       (StatusTrb.Word3 >> 16) & 0x1,
                       1);
}

int
main(void)
{
    int Passed;

    Passed = TestDescriptorRead() &&
             TestControlWrite() &&
             TestNoDataControl();

    if (!Passed)
        return 1;

    puts("PASS xhci_control_trb");
    return 0;
}
