/*
 * NTFS Driver Test Program for ReactOS LiveCD
 * Cross-compiled with: x86_64-w64-mingw32-gcc -o ntfs_test.exe ntfs_test.c
 *
 * Reads files from D:\ (secondary NTFS disk), verifies content,
 * and reports results via COM1 serial port.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HANDLE hSerial = INVALID_HANDLE_VALUE;

static void serial_init(void)
{
    DCB dcb = {0};

    hSerial = CreateFileA("COM1", GENERIC_WRITE, 0, NULL,
                          OPEN_EXISTING, 0, NULL);
    if (hSerial == INVALID_HANDLE_VALUE)
        return;

    dcb.DCBlength = sizeof(dcb);
    GetCommState(hSerial, &dcb);
    dcb.BaudRate = CBR_115200;
    dcb.ByteSize = 8;
    dcb.StopBits = ONESTOPBIT;
    dcb.Parity   = NOPARITY;
    SetCommState(hSerial, &dcb);
}

static void serial_puts(const char *s)
{
    DWORD written;
    if (hSerial != INVALID_HANDLE_VALUE)
        WriteFile(hSerial, s, (DWORD)strlen(s), &written, NULL);
}

static void serial_printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    serial_puts(buf);
}

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static void test_pass(const char *name)
{
    tests_run++;
    tests_passed++;
    serial_printf("PASS %s\n", name);
}

static void test_fail(const char *name, const char *reason)
{
    tests_run++;
    tests_failed++;
    serial_printf("FAIL %s: %s\n", name, reason);
}

/* Check that a file exists */
static BOOL file_exists(const char *path)
{
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES);
}

/* Read entire file into buffer. Returns bytes read, or -1 on error. */
static int read_file(const char *path, char *buf, int bufsize)
{
    HANDLE hFile;
    DWORD bytesRead;

    hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
        return -1;

    if (!ReadFile(hFile, buf, (DWORD)bufsize - 1, &bytesRead, NULL))
    {
        CloseHandle(hFile);
        return -1;
    }

    buf[bytesRead] = '\0';
    CloseHandle(hFile);
    return (int)bytesRead;
}

/* Get file size. Returns -1 on error. */
static LONGLONG get_file_size(const char *path)
{
    HANDLE hFile;
    LARGE_INTEGER size;

    hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
        return -1;

    if (!GetFileSizeEx(hFile, &size))
    {
        CloseHandle(hFile);
        return -1;
    }

    CloseHandle(hFile);
    return size.QuadPart;
}

/*
 * Strip trailing whitespace (newlines, spaces) from a string.
 */
static void strip_trailing(char *s)
{
    int len = (int)strlen(s);
    while (len > 0 && (s[len-1] == '\n' || s[len-1] == '\r' || s[len-1] == ' '))
        s[--len] = '\0';
}

/* ---- Test Cases ---- */

static void test_file_read(const char *drive)
{
    char path[MAX_PATH];
    char buf[256];

    snprintf(path, sizeof(path), "%s\\hello.txt", drive);
    int n = read_file(path, buf, sizeof(buf));
    if (n < 0)
    {
        test_fail("file_read_hello", "cannot open hello.txt");
        return;
    }
    strip_trailing(buf);
    if (strcmp(buf, "Hello from NTFS!") == 0)
        test_pass("file_read_hello");
    else
        test_fail("file_read_hello", buf);
}

static void test_nested_file(const char *drive)
{
    char path[MAX_PATH];
    char buf[256];

    snprintf(path, sizeof(path), "%s\\subdir\\nested.txt", drive);
    int n = read_file(path, buf, sizeof(buf));
    if (n < 0)
    {
        test_fail("nested_file", "cannot open subdir\\nested.txt");
        return;
    }
    strip_trailing(buf);
    if (strcmp(buf, "Nested file content") == 0)
        test_pass("nested_file");
    else
        test_fail("nested_file", buf);
}

static void test_directory_listing(const char *drive)
{
    char path[MAX_PATH];
    WIN32_FIND_DATAA ffd;
    HANDLE hFind;
    int count = 0;

    snprintf(path, sizeof(path), "%s\\*", drive);
    hFind = FindFirstFileA(path, &ffd);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        test_fail("dir_listing_root", "FindFirstFile failed");
        return;
    }
    do {
        count++;
    } while (FindNextFileA(hFind, &ffd));
    FindClose(hFind);

    /* Expect at least hello.txt, subdir, random.bin, random.bin.md5, ntfs_test.exe */
    if (count >= 4)
        test_pass("dir_listing_root");
    else
    {
        char reason[64];
        snprintf(reason, sizeof(reason), "only %d entries", count);
        test_fail("dir_listing_root", reason);
    }
}

static void test_file_with_spaces(const char *drive)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\file with spaces.txt", drive);
    if (file_exists(path))
        test_pass("file_with_spaces");
    else
        test_fail("file_with_spaces", "file not found");
}

static void test_long_filename(const char *drive)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path),
             "%s\\this_is_a_very_long_filename_to_test_ntfs_long_name_support.txt",
             drive);
    if (file_exists(path))
        test_pass("long_filename");
    else
        test_fail("long_filename", "file not found");
}

static void test_deep_directory(const char *drive)
{
    char path[MAX_PATH];
    char buf[256];

    snprintf(path, sizeof(path),
             "%s\\deep\\nested\\directory\\structure\\leaf.txt", drive);
    int n = read_file(path, buf, sizeof(buf));
    if (n < 0)
    {
        test_fail("deep_directory", "cannot open deep nested file");
        return;
    }
    strip_trailing(buf);
    if (strcmp(buf, "deep") == 0)
        test_pass("deep_directory");
    else
        test_fail("deep_directory", buf);
}

static void test_many_files(const char *drive)
{
    char path[MAX_PATH];
    char buf[256];
    int ok = 0;

    for (int i = 1; i <= 100; i++)
    {
        snprintf(path, sizeof(path), "%s\\many\\file_%d.txt", drive, i);
        int n = read_file(path, buf, sizeof(buf));
        if (n < 0) continue;
        strip_trailing(buf);
        char expected[64];
        snprintf(expected, sizeof(expected), "file number %d", i);
        if (strcmp(buf, expected) == 0) ok++;
    }

    if (ok == 100)
        test_pass("many_files_100");
    else
    {
        char reason[64];
        snprintf(reason, sizeof(reason), "%d/100 correct", ok);
        test_fail("many_files_100", reason);
    }
}

static void test_large_file(const char *drive)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\large.bin", drive);
    LONGLONG size = get_file_size(path);
    if (size == 10 * 1024 * 1024)
        test_pass("large_file_10mb");
    else
    {
        char reason[64];
        snprintf(reason, sizeof(reason), "size=%lld expected=%d", size, 10*1024*1024);
        test_fail("large_file_10mb", reason);
    }
}

/*
 * Try drive letters D: through Z: to find our test disk.
 * We identify it by looking for a marker file.
 */
static BOOL find_test_drive(char *out_drive)
{
    char path[MAX_PATH];
    for (char letter = 'D'; letter <= 'Z'; letter++)
    {
        snprintf(path, sizeof(path), "%c:\\.ntfs_test_marker", letter);
        if (file_exists(path))
        {
            snprintf(out_drive, 4, "%c:", letter);
            return TRUE;
        }
    }
    return FALSE;
}

int main(void)
{
    char drive[4];

    /* Small delay to let the system settle after boot */
    Sleep(5000);

    serial_init();
    serial_puts("TEST_START\n");

    if (!find_test_drive(drive))
    {
        serial_puts("FAIL find_drive: no test disk found (looked for .ntfs_test_marker on D:-Z:)\n");
        serial_puts("TEST_DONE 0 0 1\n");
        if (hSerial != INVALID_HANDLE_VALUE)
            CloseHandle(hSerial);
        return 1;
    }

    serial_printf("INFO test_drive=%s\n", drive);

    /* Run tests based on which marker content we find */
    char marker[256];
    char marker_path[MAX_PATH];
    snprintf(marker_path, sizeof(marker_path), "%s\\.ntfs_test_marker", drive);
    read_file(marker_path, marker, sizeof(marker));
    strip_trailing(marker);

    if (strcmp(marker, "basic_read") == 0)
    {
        test_file_read(drive);
        test_nested_file(drive);
        test_directory_listing(drive);
    }
    else if (strcmp(marker, "stress") == 0)
    {
        test_many_files(drive);
        test_large_file(drive);
    }
    else if (strcmp(marker, "special") == 0)
    {
        test_file_with_spaces(drive);
        test_long_filename(drive);
        test_deep_directory(drive);
    }
    else
    {
        /* Run all tests */
        test_file_read(drive);
        test_nested_file(drive);
        test_directory_listing(drive);
        test_file_with_spaces(drive);
        test_long_filename(drive);
        test_deep_directory(drive);
        test_many_files(drive);
        test_large_file(drive);
    }

    serial_printf("TEST_DONE %d %d %d\n", tests_run, tests_passed, tests_failed);

    if (hSerial != INVALID_HANDLE_VALUE)
        CloseHandle(hSerial);

    return tests_failed > 0 ? 1 : 0;
}
