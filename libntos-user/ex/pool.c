#include <ntos_user.h>

#include <stdlib.h>
#include <string.h>

typedef struct _POOL_HEADER {
    size_t Size;
    ULONG Tag;
    struct _POOL_HEADER *Next;
    struct _POOL_HEADER *Prev;
} POOL_HEADER;

static pthread_mutex_t PoolLock = PTHREAD_MUTEX_INITIALIZER;
static POOL_HEADER *PoolList;
static size_t PoolAllocations;
static size_t PoolBytes;

PVOID
NTAPI
ExAllocatePoolWithTag(POOL_TYPE PoolType, size_t NumberOfBytes, ULONG Tag)
{
    POOL_HEADER *Header;

    (void)PoolType;

    Header = calloc(1, sizeof(*Header) + NumberOfBytes);
    if (!Header)
        return NULL;

    Header->Size = NumberOfBytes;
    Header->Tag = Tag;

    pthread_mutex_lock(&PoolLock);
    Header->Next = PoolList;
    if (PoolList)
        PoolList->Prev = Header;
    PoolList = Header;
    PoolAllocations++;
    PoolBytes += NumberOfBytes;
    pthread_mutex_unlock(&PoolLock);

    return Header + 1;
}

void
NTAPI
ExFreePoolWithTag(PVOID P, ULONG Tag)
{
    POOL_HEADER *Header;

    if (!P)
        return;

    Header = ((POOL_HEADER *)P) - 1;
    (void)Tag;

    pthread_mutex_lock(&PoolLock);
    if (Header->Prev)
        Header->Prev->Next = Header->Next;
    else
        PoolList = Header->Next;
    if (Header->Next)
        Header->Next->Prev = Header->Prev;
    PoolAllocations--;
    PoolBytes -= Header->Size;
    pthread_mutex_unlock(&PoolLock);

    memset(Header, 0xDD, sizeof(*Header) + Header->Size);
    free(Header);
}

void
NTAPI
ExFreePool(PVOID P)
{
    ExFreePoolWithTag(P, 0);
}

size_t
NTAPI
NtosUserPoolOutstandingAllocations(void)
{
    size_t Count;

    pthread_mutex_lock(&PoolLock);
    Count = PoolAllocations;
    pthread_mutex_unlock(&PoolLock);

    return Count;
}

size_t
NTAPI
NtosUserPoolOutstandingBytes(void)
{
    size_t Bytes;

    pthread_mutex_lock(&PoolLock);
    Bytes = PoolBytes;
    pthread_mutex_unlock(&PoolLock);

    return Bytes;
}
