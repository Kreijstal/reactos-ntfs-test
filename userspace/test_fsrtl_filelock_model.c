/*
 * Userspace reducer for ReactOS ntoskrnl/fsrtl/filelock.c byte-range lock
 * bookkeeping. This is intentionally small: it models the RangeTable +
 * SharedLocks state that FsRtlFastUnlockSingle mutates, so we can exercise
 * unlock/rebuild cases without QEMU or a live kernel.
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RANGES 4096
#define THREADS 4
#define ITERS 20000

typedef struct Range {
    int64_t start;
    int64_t end;
    unsigned key;
    uintptr_t process;
    int exclusive;
} Range;

typedef struct SharedRange {
    struct SharedRange *prev;
    struct SharedRange *next;
    Range r;
} SharedRange;

typedef struct LockInfo {
    Range table[MAX_RANGES];
    size_t count;
    SharedRange shared_head;
    unsigned generation;
    pthread_mutex_t mutex;
} LockInfo;

typedef struct FileLock {
    LockInfo *info;
} FileLock;

static int range_overlap(const Range *a, const Range *b)
{
    return a->start < b->end && b->start < a->end;
}

static void list_init(SharedRange *head)
{
    head->prev = head;
    head->next = head;
}

static void list_insert_tail(SharedRange *head, SharedRange *node)
{
    node->prev = head->prev;
    node->next = head;
    head->prev->next = node;
    head->prev = node;
}

static void list_remove(SharedRange *node)
{
    node->prev->next = node->next;
    node->next->prev = node->prev;
    node->prev = NULL;
    node->next = NULL;
}

static int table_find_overlap(LockInfo *li, const Range *needle)
{
    for (size_t i = 0; i < li->count; ++i) {
        if (range_overlap(&li->table[i], needle))
            return (int)i;
    }
    return -1;
}

static void table_delete_at(LockInfo *li, size_t idx)
{
    assert(idx < li->count);
    memmove(&li->table[idx], &li->table[idx + 1],
            (li->count - idx - 1) * sizeof(li->table[0]));
    li->count--;
}

static void table_insert_or_merge_shared(LockInfo *li, const Range *r)
{
    assert(!r->exclusive);
    for (size_t i = 0; i < li->count; ++i) {
        if (!li->table[i].exclusive && range_overlap(&li->table[i], r)) {
            if (r->start < li->table[i].start)
                li->table[i].start = r->start;
            if (r->end > li->table[i].end)
                li->table[i].end = r->end;
            return;
        }
    }
    assert(li->count < MAX_RANGES);
    li->table[li->count++] = *r;
}

static void init_file_lock(FileLock *fl)
{
    fl->info = calloc(1, sizeof(*fl->info));
    assert(fl->info != NULL);
    list_init(&fl->info->shared_head);
    pthread_mutex_init(&fl->info->mutex, NULL);
}

static void destroy_file_lock(FileLock *fl)
{
    SharedRange *head = &fl->info->shared_head;
    SharedRange *it = head->next;
    while (it != head) {
        SharedRange *next = it->next;
        free(it);
        it = next;
    }
    pthread_mutex_destroy(&fl->info->mutex);
    free(fl->info);
    fl->info = NULL;
}

static void lock_exclusive(FileLock *fl, int64_t start, int64_t length,
                           uintptr_t process, unsigned key)
{
    LockInfo *li = fl->info;
    Range r = { start, start + length, key, process, 1 };
    assert(table_find_overlap(li, &r) < 0);
    assert(li->count < MAX_RANGES);
    li->table[li->count++] = r;
}

static void lock_shared(FileLock *fl, int64_t start, int64_t length,
                        uintptr_t process, unsigned key)
{
    LockInfo *li = fl->info;
    Range r = { start, start + length, key, process, 0 };
    SharedRange *sr = calloc(1, sizeof(*sr));
    assert(sr != NULL);
    sr->r = r;
    list_insert_tail(&li->shared_head, sr);
    table_insert_or_merge_shared(li, &r);
}

static int unlock_single_unsynchronized(FileLock *fl, int64_t start, int64_t length,
                                        uintptr_t process, unsigned key)
{
    LockInfo *li = fl->info;
    Range find = { start, start + length, key, process, 0 };
    int idx = table_find_overlap(li, &find);
    Range old;
    int found_shared = 0;

    if (idx < 0)
        return 0;

    old = li->table[idx];
    if (old.exclusive) {
        if (old.key != key || old.process != process ||
            old.start != start || old.end != start + length)
            return 0;
        table_delete_at(li, (size_t)idx);
    } else {
        SharedRange *head = &li->shared_head;
        SharedRange *it;
        for (it = head->next; it != head; it = it->next) {
            if (it->r.start == start && it->r.end == start + length &&
                it->r.key == key && it->r.process == process) {
                found_shared = 1;
                break;
            }
        }
        if (!found_shared)
            return 0;

        list_remove(it);
        free(it);
        table_delete_at(li, (size_t)idx);

        for (it = head->next; it != head; it = it->next) {
            if (range_overlap(&old, &it->r))
                table_insert_or_merge_shared(li, &it->r);
        }
    }

    li->generation++;
    return 1;
}

static int unlock_single_synchronized(FileLock *fl, int64_t start, int64_t length,
                                      uintptr_t process, unsigned key)
{
    int ok;
    pthread_mutex_lock(&fl->info->mutex);
    ok = unlock_single_unsynchronized(fl, start, length, process, key);
    pthread_mutex_unlock(&fl->info->mutex);
    return ok;
}

static void assert_integrity(FileLock *fl)
{
    LockInfo *li = fl->info;
    SharedRange *head = &li->shared_head;
    size_t shared_count = 0;

    for (SharedRange *it = head->next; it != head; it = it->next) {
        assert(it->next->prev == it);
        assert(it->prev->next == it);
        shared_count++;
        assert(shared_count < MAX_RANGES);
    }

    for (size_t i = 0; i < li->count; ++i) {
        assert(li->table[i].start < li->table[i].end);
        for (size_t j = i + 1; j < li->count; ++j) {
            if (range_overlap(&li->table[i], &li->table[j])) {
                assert(!li->table[i].exclusive);
                assert(!li->table[j].exclusive);
            }
        }
    }
}

static void test_exclusive_roundtrip(void)
{
    FileLock fl;
    init_file_lock(&fl);
    lock_exclusive(&fl, 10, 5, 1, 77);
    assert(unlock_single_synchronized(&fl, 10, 5, 1, 77));
    assert(fl.info->count == 0);
    assert_integrity(&fl);
    destroy_file_lock(&fl);
}

static void test_shared_rebuild(void)
{
    FileLock fl;
    init_file_lock(&fl);
    lock_shared(&fl, 0, 100, 1, 1);
    lock_shared(&fl, 50, 100, 2, 2);
    lock_shared(&fl, 200, 50, 3, 3);
    assert(fl.info->count == 2);
    assert(unlock_single_synchronized(&fl, 0, 100, 1, 1));
    assert_integrity(&fl);
    assert(unlock_single_synchronized(&fl, 50, 100, 2, 2));
    assert(unlock_single_synchronized(&fl, 200, 50, 3, 3));
    assert(fl.info->count == 0);
    destroy_file_lock(&fl);
}

static void *race_worker(void *arg)
{
    FileLock *fl = arg;
    uintptr_t proc = (uintptr_t)pthread_self();
    for (int i = 0; i < ITERS; ++i) {
        int64_t base = (i % 128) * 8;
        pthread_mutex_lock(&fl->info->mutex);
        lock_shared(fl, base, 8, proc, (unsigned)i);
        unlock_single_unsynchronized(fl, base, 8, proc, (unsigned)i);
        pthread_mutex_unlock(&fl->info->mutex);
    }
    return NULL;
}

static void test_threaded_synchronized(void)
{
    FileLock fl;
    pthread_t threads[THREADS];
    init_file_lock(&fl);
    for (int i = 0; i < THREADS; ++i)
        assert(pthread_create(&threads[i], NULL, race_worker, &fl) == 0);
    for (int i = 0; i < THREADS; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    assert_integrity(&fl);
    assert(fl.info->count == 0);
    destroy_file_lock(&fl);
}

int main(void)
{
    test_exclusive_roundtrip();
    test_shared_rebuild();
    test_threaded_synchronized();
    puts("PASS fsrtl_filelock_model");
    return 0;
}
