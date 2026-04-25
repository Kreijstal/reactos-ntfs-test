#define _GNU_SOURCE
#include <ntifs.h>

#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PE_DOS_MAGIC 0x5A4D
#define PE_NT_MAGIC 0x00004550
#define PE_AMD64 0x8664
#define PE_OPT64_MAGIC 0x20B
#define IMAGE_DIRECTORY_ENTRY_IMPORT 1
#define IMAGE_DIRECTORY_ENTRY_BASERELOC 5
#define IMAGE_REL_BASED_DIR64 10
#define IMAGE_SCN_MEM_EXECUTE 0x20000000
#define IMAGE_SCN_MEM_READ 0x40000000
#define IMAGE_SCN_MEM_WRITE 0x80000000

typedef struct __attribute__((packed)) _IMAGE_DOS_HEADER {
    uint16_t e_magic;
    uint8_t pad[58];
    int32_t e_lfanew;
} IMAGE_DOS_HEADER;

typedef struct __attribute__((packed)) _IMAGE_FILE_HEADER {
    uint16_t Machine;
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
} IMAGE_FILE_HEADER;

typedef struct __attribute__((packed)) _IMAGE_DATA_DIRECTORY {
    uint32_t VirtualAddress;
    uint32_t Size;
} IMAGE_DATA_DIRECTORY;

typedef struct __attribute__((packed)) _IMAGE_OPTIONAL_HEADER64 {
    uint16_t Magic;
    uint8_t MajorLinkerVersion;
    uint8_t MinorLinkerVersion;
    uint32_t SizeOfCode;
    uint32_t SizeOfInitializedData;
    uint32_t SizeOfUninitializedData;
    uint32_t AddressOfEntryPoint;
    uint32_t BaseOfCode;
    uint64_t ImageBase;
    uint32_t SectionAlignment;
    uint32_t FileAlignment;
    uint16_t MajorOperatingSystemVersion;
    uint16_t MinorOperatingSystemVersion;
    uint16_t MajorImageVersion;
    uint16_t MinorImageVersion;
    uint16_t MajorSubsystemVersion;
    uint16_t MinorSubsystemVersion;
    uint32_t Win32VersionValue;
    uint32_t SizeOfImage;
    uint32_t SizeOfHeaders;
    uint32_t CheckSum;
    uint16_t Subsystem;
    uint16_t DllCharacteristics;
    uint64_t SizeOfStackReserve;
    uint64_t SizeOfStackCommit;
    uint64_t SizeOfHeapReserve;
    uint64_t SizeOfHeapCommit;
    uint32_t LoaderFlags;
    uint32_t NumberOfRvaAndSizes;
    IMAGE_DATA_DIRECTORY DataDirectory[16];
} IMAGE_OPTIONAL_HEADER64;

typedef struct __attribute__((packed)) _IMAGE_SECTION_HEADER {
    uint8_t Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
} IMAGE_SECTION_HEADER;

typedef struct __attribute__((packed)) _IMAGE_IMPORT_DESCRIPTOR {
    uint32_t OriginalFirstThunk;
    uint32_t TimeDateStamp;
    uint32_t ForwarderChain;
    uint32_t Name;
    uint32_t FirstThunk;
} IMAGE_IMPORT_DESCRIPTOR;

typedef struct __attribute__((packed)) _IMAGE_BASE_RELOCATION {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
} IMAGE_BASE_RELOCATION;

typedef struct _LOADED_PE {
    uint8_t *Image;
    size_t ImageSize;
    uint64_t PreferredBase;
    uint64_t ActualBase;
    uint32_t EntryRva;
} LOADED_PE;

typedef NTSTATUS (NTAPI *PDRIVER_ENTRY)(PDRIVER_OBJECT DriverObject,
                                        PUNICODE_STRING RegistryPath);

static uint16_t read_u16(const void *p) { uint16_t v; memcpy(&v, p, sizeof(v)); return v; }
static uint64_t read_u64(const void *p) { uint64_t v; memcpy(&v, p, sizeof(v)); return v; }
static void write_u64(void *p, uint64_t v) { memcpy(p, &v, sizeof(v)); }

static void *
NTAPI
ntos_memcpy(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
    return dest;
}

static void *
NTAPI
ntos_memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (d > s && d < s + n)
    {
        for (size_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    else
    {
        for (size_t i = 0; i < n; i++)
            d[i] = s[i];
    }
    return dest;
}

static void *
NTAPI
ntos_memset(void *dest, int c, size_t n)
{
    uint8_t *d = dest;

    for (size_t i = 0; i < n; i++)
        d[i] = (uint8_t)c;
    return dest;
}

static int
NTAPI
ntos_wcscmp(const WCHAR *a, const WCHAR *b)
{
    while (*a && *a == *b)
    {
        a++;
        b++;
    }
    return (int)*a - (int)*b;
}

static size_t
NTAPI
ntos_wcslen(const WCHAR *s)
{
    size_t len = 0;

    while (s[len])
        len++;
    return len;
}

static WCHAR *
NTAPI
ntos_wcscpy(WCHAR *dest, const WCHAR *src)
{
    WCHAR *out = dest;

    while ((*dest++ = *src++) != 0)
        ;
    return out;
}

static WCHAR *
NTAPI
ntos_wcsncpy(WCHAR *dest, const WCHAR *src, size_t n)
{
    size_t i = 0;

    for (; i < n && src[i]; i++)
        dest[i] = src[i];
    for (; i < n; i++)
        dest[i] = 0;
    return dest;
}

static WCHAR *
NTAPI
ntos_wcscat(WCHAR *dest, const WCHAR *src)
{
    ntos_wcscpy(dest + ntos_wcslen(dest), src);
    return dest;
}

static WCHAR *
NTAPI
ntos_wcsrchr(const WCHAR *s, WCHAR c)
{
    const WCHAR *last = NULL;

    do
    {
        if (*s == c)
            last = s;
    } while (*s++);
    return (WCHAR *)last;
}

static int
NTAPI
ntos_strnicmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];

        if (ca >= 'A' && ca <= 'Z')
            ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb || !ca || !cb)
            return (int)ca - (int)cb;
    }
    return 0;
}

static int
NTAPI
ntos_dbgprint_stub(void)
{
    return 0;
}

static void *xrealloc(void *ptr, size_t size)
{
    void *out = realloc(ptr, size);
    if (!out)
    {
        perror("realloc");
        exit(1);
    }
    return out;
}

static void *rva_ptr(LOADED_PE *pe, uint32_t rva, size_t size)
{
    if ((uint64_t)rva + size > pe->ImageSize)
        return NULL;
    return pe->Image + rva;
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long len;

    if (!f)
    {
        perror(path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0)
    {
        perror(path);
        fclose(f);
        return NULL;
    }

    buf = malloc((size_t)len);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len)
    {
        perror(path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)len;
    return buf;
}

static int load_pe(const char *path, LOADED_PE *pe)
{
    size_t file_size;
    uint8_t *file = read_file(path, &file_size);
    IMAGE_DOS_HEADER *dos;
    IMAGE_FILE_HEADER *fh;
    IMAGE_OPTIONAL_HEADER64 *oh;
    IMAGE_SECTION_HEADER *sections;
    uint8_t *nt;

    if (!file)
        return -1;

    if (file_size < sizeof(*dos))
        goto invalid;
    dos = (IMAGE_DOS_HEADER *)file;
    if (dos->e_magic != PE_DOS_MAGIC || dos->e_lfanew <= 0 ||
        (size_t)dos->e_lfanew + 4 + sizeof(*fh) > file_size)
        goto invalid;

    nt = file + dos->e_lfanew;
    if (*(uint32_t *)nt != PE_NT_MAGIC)
        goto invalid;
    fh = (IMAGE_FILE_HEADER *)(nt + 4);
    if (fh->Machine != PE_AMD64)
    {
        fprintf(stderr, "unsupported PE machine 0x%x\n", fh->Machine);
        free(file);
        return -1;
    }
    oh = (IMAGE_OPTIONAL_HEADER64 *)(fh + 1);
    if ((uint8_t *)oh + fh->SizeOfOptionalHeader > file + file_size ||
        oh->Magic != PE_OPT64_MAGIC)
        goto invalid;

    memset(pe, 0, sizeof(*pe));
    pe->ImageSize = oh->SizeOfImage;
    pe->PreferredBase = oh->ImageBase;
    pe->EntryRva = oh->AddressOfEntryPoint;
    pe->Image = mmap(NULL, pe->ImageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pe->Image == MAP_FAILED)
    {
        perror("mmap");
        free(file);
        return -1;
    }
    pe->ActualBase = (uint64_t)(uintptr_t)pe->Image;

    if (oh->SizeOfHeaders > file_size || oh->SizeOfHeaders > pe->ImageSize)
        goto invalid_mapped;
    memcpy(pe->Image, file, oh->SizeOfHeaders);

    sections = (IMAGE_SECTION_HEADER *)((uint8_t *)oh + fh->SizeOfOptionalHeader);
    if ((uint8_t *)sections + fh->NumberOfSections * sizeof(*sections) > file + file_size)
        goto invalid_mapped;

    for (uint16_t i = 0; i < fh->NumberOfSections; i++)
    {
        IMAGE_SECTION_HEADER *s = &sections[i];
        uint32_t raw_size = s->SizeOfRawData;
        if ((uint64_t)s->VirtualAddress + s->VirtualSize > pe->ImageSize)
            goto invalid_mapped;
        if (raw_size && ((uint64_t)s->PointerToRawData + raw_size > file_size ||
                         (uint64_t)s->VirtualAddress + raw_size > pe->ImageSize))
            goto invalid_mapped;
        if (raw_size)
            memcpy(pe->Image + s->VirtualAddress, file + s->PointerToRawData, raw_size);
    }

    memcpy(pe->Image + dos->e_lfanew, nt, 4 + sizeof(*fh) + fh->SizeOfOptionalHeader);
    free(file);
    return 0;

invalid_mapped:
    munmap(pe->Image, pe->ImageSize);
invalid:
    fprintf(stderr, "%s: invalid or unsupported PE32+ image\n", path);
    free(file);
    return -1;
}

static IMAGE_OPTIONAL_HEADER64 *optional_header(LOADED_PE *pe)
{
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)pe->Image;
    IMAGE_FILE_HEADER *fh = (IMAGE_FILE_HEADER *)(pe->Image + dos->e_lfanew + 4);
    return (IMAGE_OPTIONAL_HEADER64 *)(fh + 1);
}

static int relocate_pe(LOADED_PE *pe)
{
    IMAGE_OPTIONAL_HEADER64 *oh = optional_header(pe);
    IMAGE_DATA_DIRECTORY dir = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    int64_t delta = (int64_t)(pe->ActualBase - pe->PreferredBase);
    uint32_t offset = 0;

    if (delta == 0 || dir.VirtualAddress == 0 || dir.Size == 0)
        return 0;

    while (offset < dir.Size)
    {
        IMAGE_BASE_RELOCATION *block = rva_ptr(pe, dir.VirtualAddress + offset, sizeof(*block));
        uint32_t count;

        if (!block || block->SizeOfBlock < sizeof(*block))
            return -1;
        count = (block->SizeOfBlock - sizeof(*block)) / sizeof(uint16_t);
        for (uint32_t i = 0; i < count; i++)
        {
            uint16_t entry = read_u16((uint8_t *)(block + 1) + i * sizeof(uint16_t));
            uint16_t type = entry >> 12;
            uint16_t off = entry & 0x0fff;
            uint8_t *where = rva_ptr(pe, block->VirtualAddress + off, sizeof(uint64_t));

            if (type == 0)
                continue;
            if (type != IMAGE_REL_BASED_DIR64 || !where)
            {
                fprintf(stderr, "unsupported relocation type %u\n", type);
                return -1;
            }
            write_u64(where, read_u64(where) + (uint64_t)delta);
        }
        offset += block->SizeOfBlock;
    }

    return 0;
}

static NTSTATUS NTAPI unimplemented_import_stub(void);

static void *resolve_import(const char *name)
{
    void *sym;

    if (strcmp(name, "memcpy") == 0)
        return ntos_memcpy;
    if (strcmp(name, "memmove") == 0)
        return ntos_memmove;
    if (strcmp(name, "memset") == 0)
        return ntos_memset;
    if (strcmp(name, "wcscat") == 0)
        return ntos_wcscat;
    if (strcmp(name, "wcscmp") == 0)
        return ntos_wcscmp;
    if (strcmp(name, "wcscpy") == 0)
        return ntos_wcscpy;
    if (strcmp(name, "wcslen") == 0)
        return ntos_wcslen;
    if (strcmp(name, "wcsncpy") == 0)
        return ntos_wcsncpy;
    if (strcmp(name, "wcsrchr") == 0)
        return ntos_wcsrchr;
    if (strcmp(name, "_strnicmp") == 0)
        return ntos_strnicmp;
    if (strcmp(name, "DbgPrint") == 0 || strcmp(name, "DbgPrintEx") == 0)
        return ntos_dbgprint_stub;
    if (strcmp(name, "__C_specific_handler") == 0)
        return unimplemented_import_stub;

    sym = dlsym(RTLD_DEFAULT, name);
    if (!sym)
        sym = dlsym(RTLD_NEXT, name);
    return sym;
}

static NTSTATUS
NTAPI
unimplemented_import_stub(void)
{
    return STATUS_NOT_IMPLEMENTED;
}

static int bind_imports(LOADED_PE *pe, int stub_missing)
{
    IMAGE_OPTIONAL_HEADER64 *oh = optional_header(pe);
    IMAGE_DATA_DIRECTORY dir = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR *desc;
    char **missing = NULL;
    size_t missing_count = 0;

    if (!dir.VirtualAddress || !dir.Size)
        return 0;

    desc = rva_ptr(pe, dir.VirtualAddress, sizeof(*desc));
    if (!desc)
        return -1;

    for (; desc->Name; desc++)
    {
        const char *dll = rva_ptr(pe, desc->Name, 1);
        uint64_t *lookup = rva_ptr(pe, desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk, sizeof(uint64_t));
        uint64_t *iat = rva_ptr(pe, desc->FirstThunk, sizeof(uint64_t));

        if (!dll || !lookup || !iat)
            return -1;

        for (size_t i = 0; lookup[i]; i++)
        {
            const char *name;
            void *sym;

            if (lookup[i] & (1ULL << 63))
            {
                fprintf(stderr, "ordinal imports are not supported for %s\n", dll);
                return -1;
            }

            name = rva_ptr(pe, (uint32_t)lookup[i] + 2, 1);
            if (!name)
                return -1;

            sym = resolve_import(name);
            if (!sym)
            {
                missing = xrealloc(missing, sizeof(*missing) * (missing_count + 1));
                missing[missing_count++] = strdup(name);
                if (stub_missing)
                {
                    iat[i] = (uint64_t)(uintptr_t)unimplemented_import_stub;
                    continue;
                }
                continue;
            }
            iat[i] = (uint64_t)(uintptr_t)sym;
        }
    }

    if (missing_count)
    {
        fprintf(stderr, "%s imports (%zu):\n",
                stub_missing ? "stubbed unresolved" : "unresolved",
                missing_count);
        for (size_t i = 0; i < missing_count; i++)
        {
            fprintf(stderr, "  %s\n", missing[i]);
            free(missing[i]);
        }
        free(missing);
        if (!stub_missing)
            return -1;
    }

    return 0;
}

int main(int argc, char **argv)
{
    LOADED_PE pe;
    DRIVER_OBJECT driver;
    UNICODE_STRING registry_path;
    WCHAR registry_buf[] = {
        '\\','R','e','g','i','s','t','r','y','\\','M','a','c','h','i','n','e','\\',
        'S','y','s','t','e','m','\\','C','u','r','r','e','n','t','C','o','n','t','r','o','l',
        'S','e','t','\\','S','e','r','v','i','c','e','s','\\','N','t','f','s',0
    };
    PDRIVER_ENTRY entry;
    NTSTATUS status;
    int stub_missing = 0;
    const char *driver_path;

    if (argc == 3 && strcmp(argv[1], "--stub-missing") == 0)
    {
        stub_missing = 1;
        driver_path = argv[2];
    }
    else if (argc == 2)
    {
        driver_path = argv[1];
    }
    else
    {
        fprintf(stderr, "usage: %s [--stub-missing] <driver.sys>\n", argv[0]);
        return 2;
    }

    if (load_pe(driver_path, &pe) != 0)
        return 1;
    if (relocate_pe(&pe) != 0)
        return 1;
    if (bind_imports(&pe, stub_missing) != 0)
        return 1;

    memset(&driver, 0, sizeof(driver));
    driver.Type = 4;
    driver.Size = sizeof(driver);
    registry_path.Buffer = registry_buf;
    registry_path.Length = sizeof(registry_buf) - sizeof(WCHAR);
    registry_path.MaximumLength = sizeof(registry_buf);

    entry = (PDRIVER_ENTRY)(void *)(pe.Image + pe.EntryRva);
    status = entry(&driver, &registry_path);
    printf("DriverEntry returned 0x%08x\n", (unsigned)status);
    printf("DriverObject.DeviceObject=%p\n", (void *)driver.DeviceObject);

    return NT_SUCCESS(status) ? 0 : 1;
}
