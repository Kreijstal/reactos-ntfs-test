/*
 * Test B-tree insert/split in memory only.
 * Creates an empty B-tree, inserts many keys, and verifies sort order.
 * No disk I/O needed — tests the pure tree logic.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs.h"

static NTFS_GLOBAL_DATA _store;
PNTFS_GLOBAL_DATA NtfsGlobalData = &_store;

/* Stubs - not used in pure in-memory test */
NTSTATUS NtfsReadDisk(PDEVICE_OBJECT o,LONGLONG a,ULONG b,ULONG c,PUCHAR d,BOOLEAN e){return STATUS_NOT_IMPLEMENTED;}
NTSTATUS NtfsWriteDisk(PDEVICE_OBJECT o,LONGLONG a,ULONG b,ULONG c,const PUCHAR d){return STATUS_NOT_IMPLEMENTED;}
NTSTATUS NtfsReadDiskCached(PDEVICE_EXTENSION v,LONGLONG a,ULONG b,PUCHAR d){return STATUS_NOT_IMPLEMENTED;}
NTSTATUS NtfsWriteDiskCached(PDEVICE_EXTENSION v,LONGLONG a,ULONG b,const PUCHAR d){return STATUS_NOT_IMPLEMENTED;}
NTSTATUS NtfsReadSectors(PDEVICE_OBJECT o,ULONG a,ULONG b,ULONG c,PUCHAR d,BOOLEAN e){return STATUS_NOT_IMPLEMENTED;}
PFILE_RECORD_HEADER NtfsCreateEmptyFileRecord(PDEVICE_EXTENSION v){return NULL;}
NTSTATUS NtfsAllocateClusters(PDEVICE_EXTENSION d,ULONG a,ULONG b,PULONG c,PULONG e){return STATUS_NOT_IMPLEMENTED;}
ULONGLONG NtfsGetFileSize(PDEVICE_EXTENSION d,PFILE_RECORD_HEADER f,PCWSTR s,ULONG l,PULONGLONG a){if(a)*a=0;return 0;}
ULONGLONG NtfsGetFreeClusters(PDEVICE_EXTENSION d){return 0;}

static size_t wlen(const WCHAR *s) { size_t n=0; while(s[n])n++; return n; }

/* Not in ntfs.h but needed */
extern PB_TREE_KEY CreateDummyKey(BOOLEAN HasChildNode);
extern LONG CompareTreeKeys(PB_TREE_KEY Key1, PB_TREE_KEY Key2, BOOLEAN CaseSensitive);

/* Verify sort order of all keys in a node (non-recursive) */
static int verify_node_sorted(PB_TREE_FILENAME_NODE node, BOOLEAN caseSensitive)
{
    PB_TREE_KEY prev = NULL, cur = node->FirstKey;
    int i = 0, errors = 0;
    while (cur) {
        if (prev && !(prev->IndexEntry->Flags & NTFS_INDEX_ENTRY_END) &&
            !(cur->IndexEntry->Flags & NTFS_INDEX_ENTRY_END)) {
            LONG cmp = CompareTreeKeys(prev, cur, caseSensitive);
            if (cmp >= 0) {
                WCHAR n1[64]={0}, n2[64]={0};
                memcpy(n1, prev->IndexEntry->FileName.Name, prev->IndexEntry->FileName.NameLength*2);
                memcpy(n2, cur->IndexEntry->FileName.Name, cur->IndexEntry->FileName.NameLength*2);
                fprintf(stderr, "  SORT ERROR at key %d: ", i);
                /* Print as ASCII */
                for(int j=0;n1[j];j++) fputc(n1[j]<128?(char)n1[j]:'?',stderr);
                fprintf(stderr, " >= ");
                for(int j=0;n2[j];j++) fputc(n2[j]<128?(char)n2[j]:'?',stderr);
                fprintf(stderr, "\n");
                errors++;
            }
        }
        prev = cur;
        cur = cur->NextKey;
        i++;
    }
    return errors;
}

/* Count all keys in tree recursively */
static int count_tree_keys(PB_TREE_FILENAME_NODE node)
{
    int count = 0;
    PB_TREE_KEY cur = node->FirstKey;
    while (cur) {
        if (!(cur->IndexEntry->Flags & NTFS_INDEX_ENTRY_END))
            count++;
        if (cur->LesserChild)
            count += count_tree_keys(cur->LesserChild);
        cur = cur->NextKey;
    }
    return count;
}

/* Verify entire tree is sorted recursively */
static int verify_tree_sorted(PB_TREE_FILENAME_NODE node, BOOLEAN caseSensitive)
{
    int errors = verify_node_sorted(node, caseSensitive);
    PB_TREE_KEY cur = node->FirstKey;
    while (cur) {
        if (cur->LesserChild)
            errors += verify_tree_sorted(cur->LesserChild, caseSensitive);
        cur = cur->NextKey;
    }
    return errors;
}

int main(void)
{
    PB_TREE tree = NULL;
    NTSTATUS status;
    int i, errors;

    memset(&_store, 0, sizeof(_store));
    ExInitializeNPagedLookasideList(&NtfsGlobalData->AttrCtxtLookasideList, NULL, NULL, 0,
                                    sizeof(NTFS_ATTR_CONTEXT), 0, 0);

    /* Create empty B-tree */
    status = CreateEmptyBTree(&tree);
    if (!NT_SUCCESS(status) || !tree) {
        fprintf(stderr, "CreateEmptyBTree failed\n");
        return 1;
    }

    printf("Inserting 500 keys...\n");

    #define NUM_KEYS 500
    for (i = 0; i < NUM_KEYS; i++) {
        char ascii[32];
        WCHAR wname[32];
        int j, len;

        snprintf(ascii, sizeof(ascii), "file_%04d.txt", i);
        len = strlen(ascii);
        for (j = 0; j < len; j++) wname[j] = (WCHAR)ascii[j];
        wname[len] = 0;

        /* Build FILENAME_ATTRIBUTE */
        ULONG fnSize = FIELD_OFFSET(FILENAME_ATTRIBUTE, Name) + len * sizeof(WCHAR);
        PFILENAME_ATTRIBUTE fn = (PFILENAME_ATTRIBUTE)calloc(1, fnSize);
        fn->DirectoryFileReferenceNumber = 5;
        fn->NameLength = len;
        fn->NameType = NTFS_FILE_NAME_WIN32;
        memcpy(fn->Name, wname, len * sizeof(WCHAR));

        PB_TREE_KEY medianKey = NULL;
        PB_TREE_FILENAME_NODE newRight = NULL;

        status = NtfsInsertKey(tree, 100 + i, fn, tree->RootNode, FALSE,
                               512, 4096, &medianKey, &newRight);
        free(fn);

        if (!NT_SUCCESS(status)) {
            fprintf(stderr, "Insert failed at %d: 0x%x\n", i, (unsigned)status);
            break;
        }

        /* If the root split, we need to handle the promoted median */
        if (medianKey) {
            /* Create a new root with medianKey pointing to old root (left) and newRight */
            PB_TREE_FILENAME_NODE newRoot = (PB_TREE_FILENAME_NODE)calloc(1, sizeof(B_TREE_FILENAME_NODE));
            PB_TREE_KEY dummyEnd = CreateDummyKey(TRUE);

            medianKey->LesserChild = tree->RootNode;
            medianKey->NextKey = dummyEnd;
            dummyEnd->LesserChild = newRight;

            newRoot->FirstKey = medianKey;
            newRoot->KeyCount = 2;
            newRoot->DiskNeedsUpdating = TRUE;
            tree->RootNode = newRoot;
        }

        /* Verify sort order every 50 inserts */
        if ((i + 1) % 50 == 0) {
            errors = verify_tree_sorted(tree->RootNode, FALSE);
            int total = count_tree_keys(tree->RootNode);
            printf("  After %d inserts: %d keys in tree, %d sort errors\n",
                   i + 1, total, errors);
            if (errors > 0) {
                printf("FAIL: B-tree sort order violated!\n");
                DestroyBTree(tree);
                return 1;
            }
        }
    }

    /* Final verification */
    errors = verify_tree_sorted(tree->RootNode, FALSE);
    int total = count_tree_keys(tree->RootNode);
    printf("\nFinal: %d keys, %d sort errors\n", total, errors);

    if (errors == 0 && total == NUM_KEYS) {
        printf("PASS: All %d keys inserted, tree is sorted.\n", NUM_KEYS);
    } else {
        printf("FAIL: %d keys (expected %d), %d sort errors\n", total, NUM_KEYS, errors);
    }

    DestroyBTree(tree);
    return (errors > 0 || total != NUM_KEYS) ? 1 : 0;
}
