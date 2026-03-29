/*
 * Minimal serial hello world for ReactOS LiveCD.
 * Cross-compile: x86_64-w64-mingw32-gcc -O2 -static -o hello_serial.exe hello_serial.c
 */
#include <windows.h>

int main(void)
{
    HANDLE h;
    DWORD written;
    DCB dcb = {0};
    const char msg[] = "HELLO_FROM_REACTOS\r\n";

    h = CreateFileA("COM1", GENERIC_WRITE, 0, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 1;

    dcb.DCBlength = sizeof(dcb);
    GetCommState(h, &dcb);
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.StopBits = ONESTOPBIT;
    dcb.Parity   = NOPARITY;
    SetCommState(h, &dcb);

    WriteFile(h, msg, sizeof(msg) - 1, &written, NULL);
    CloseHandle(h);
    return 0;
}
