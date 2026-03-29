#include <windows.h>

void _start(void)
{
    HANDLE h;
    DWORD written;
    DCB dcb = {0};
    const char msg[] = "HELLO_FROM_REACTOS\r\n";

    h = CreateFileA("COM1", GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE)
    {
        dcb.DCBlength = sizeof(dcb);
        GetCommState(h, &dcb);
        dcb.BaudRate = CBR_115200;
        dcb.ByteSize = 8;
        dcb.StopBits = ONESTOPBIT;
        dcb.Parity   = NOPARITY;
        SetCommState(h, &dcb);

        WriteFile(h, msg, sizeof(msg) - 1, &written, NULL);
        CloseHandle(h);
    }
    ExitProcess(0);
}
