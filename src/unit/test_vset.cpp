/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

/* Ensure assert() is never compiled out, even in Release builds. */
#undef NDEBUG
#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include "allocator_defrag.h"
#include "entry.h"
#include "fmacros.h"
#include "vset.h"
#include "zmalloc.h"

/* Declared in server.h, which this file does not include. */
void *activeDefragAlloc(void *ptr);
}

typedef entry mock_entry;

static mock_entry *mockCreateEntry(const char *keystr, long long expiry) {
    sds field = sdsnew(keystr);
    mock_entry *e = entryCreate(field, sdsnew("value"), expiry);
    sdsfree(field);
    return e;
}

static void mockFreeEntry(void *entry) {
    entryFree((mock_entry *)entry);
}

static mock_entry *mockEntryUpdate(mock_entry *entry, long long expiry) {
    sds field = entryGetField(entry);
    size_t len;
    mock_entry *new_entry = entryCreate(field, sdsdup(entryGetValue(entry, &len)), expiry);
    entryFree(entry);
    return new_entry;
}

static long long mockGetExpiry(const void *entry) {
    return entryGetExpiry((const mock_entry *)entry);
}

/* Global array to simulate a test database */
static mock_entry *mock_entries[10000];
static int mock_entry_count = 0;

/* --------- volatileEntryType Callbacks --------- */
static long long mock_entry_get_expiry(const void *entry) {
    return mockGetExpiry(entry);
}

static int mock_entry_expire(void *entry, void *ctx) {
    mock_entry *e = (mock_entry *)entry;
    long long now = *(long long *)ctx;
    (void)now;
    serverAssert(mock_entry_get_expiry(entry) <= now);
    for (int i = 0; i < mock_entry_count; i++) {
        if (mock_entries[i] == e) {
            mockFreeEntry(e);
            mock_entries[i] = mock_entries[--mock_entry_count];
            return 1;
        }
    }
    return 0;
}

/* --------- Helper Functions --------- */
static mock_entry *mock_entry_create(const char *keystr, long long expiry) {
    return mockCreateEntry(keystr, expiry);
}

static int insert_mock_entry(vset *set) {
    if (mock_entry_count >= 10000) return 0;
    char keybuf[32];
    snprintf(keybuf, sizeof(keybuf), "key_%d", mock_entry_count);

    long long expiry = rand() % 10000 + 100;
    mock_entry *e = mock_entry_create(keybuf, expiry);
    assert(vsetAddEntry(set, mockGetExpiry, e));
    mock_entries[mock_entry_count++] = e;
    return 0;
}

static int insert_mock_entry_with_expiry(vset *set, long long expiry) {
    if (mock_entry_count >= 10000) return 0;
    char keybuf[32];
    snprintf(keybuf, sizeof(keybuf), "key_%d", mock_entry_count);

    mock_entry *e = mock_entry_create(keybuf, expiry);
    assert(vsetAddEntry(set, mockGetExpiry, e));
    mock_entries[mock_entry_count++] = e;
    return 0;
}

static int update_mock_entry(vset *set) {
    if (mock_entry_count == 0) return 0;
    int idx = rand() % mock_entry_count;
    mock_entry *old = mock_entries[idx];
    long long old_expiry = mockGetExpiry(old);
    long long new_expiry = old_expiry + (rand() % 500);
    mock_entry *updated = mockEntryUpdate(old, new_expiry);
    mock_entries[idx] = updated;
    assert(vsetUpdateEntry(set, mockGetExpiry, old, updated, old_expiry, new_expiry));
    return 0;
}

static int remove_mock_entry(vset *set) {
    if (mock_entry_count == 0) return 0;
    int idx = rand() % mock_entry_count;
    mock_entry *e = mock_entries[idx];
    assert(vsetRemoveEntry(set, mockGetExpiry, e));
    mockFreeEntry(e);
    mock_entries[idx] = mock_entries[--mock_entry_count];
    return 0;
}

static int expire_mock_entries(vset *set, mstime_t now) {
    vsetRemoveExpired(set, mockGetExpiry, mock_entry_expire, now, mock_entry_count, &now);
    return 0;
}

static void *mock_defragfn(void *ptr) {
    size_t size = zmalloc_usable_size(ptr);
    void *newptr = zmalloc(size);
    memcpy(newptr, ptr, size);
    zfree(ptr);
    /* Update mock_entries to track the new pointer so that expire/remove
     * callbacks can still find the entry after defrag. */
    for (int i = 0; i < mock_entry_count; i++) {
        if ((void *)mock_entries[i] == ptr) {
            mock_entries[i] = (mock_entry *)newptr;
            break;
        }
    }
    return newptr;
}

static size_t defrag_vset(vset *set, size_t cursor, size_t steps) {
    if (steps == 0) steps = ULONG_MAX;
    do {
        cursor = vsetScanDefrag(set, cursor, mock_defragfn);
        steps--;
    } while (cursor != 0 && steps > 0);
    return cursor;
}

static int free_mock_entries(void) {
    for (int i = 0; i < mock_entry_count; i++) {
        mock_entry *e = mock_entries[i];
        mockFreeEntry(e);
    }
    mock_entry_count = 0;
    return 0;
}

class VsetTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        allocatorDefragInit();
    }

    void TearDown() override {
        free_mock_entries();
    }
};

TEST_F(VsetTest, TestVsetAddAndIterate) {
    vset set;
    vsetInit(&set);

    mock_entry *e1 = mockCreateEntry("item1", 123);
    mock_entry *e2 = mockCreateEntry("item2", 456);

    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e1));
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e2));

    ASSERT_FALSE(vsetIsEmpty(&set));

    vsetIterator it;
    vsetInitIterator(&set, &it);

    void *entry;
    int count = 0;
    while (vsetNext(&it, &entry)) {
        ASSERT_NE(entry, nullptr);
        count++;
    }

    ASSERT_EQ(count, 2);

    vsetResetIterator(&it);
    vsetRelease(&set);
    mockFreeEntry(e1);
    mockFreeEntry(e2);
}

TEST_F(VsetTest, TestVsetGetSize) {
    vset set;
    vsetInit(&set);

    ASSERT_EQ(vsetSize(&set), (size_t)0);

    const long long expiry_time = 1000LL;
    const size_t total_entries = 250;

    mock_entry **entries = (mock_entry **)zmalloc(sizeof(mock_entry *) * total_entries);
    ASSERT_NE(entries, nullptr);

    for (size_t i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "entry_%zu", i);
        entries[i] = mockCreateEntry(key_buf, expiry_time);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }

    ASSERT_FALSE(vsetIsEmpty(&set));

    ASSERT_EQ(vsetSize(&set), total_entries);

    vsetRelease(&set);
    for (size_t i = 0; i < total_entries; i++) mockFreeEntry(entries[i]);
    zfree(entries);
}

static size_t count_by_iteration(vset *set) {
    vsetIterator it;
    vsetInitIterator(set, &it);
    void *entry;
    size_t count = 0;
    while (vsetNext(&it, &entry)) count++;
    vsetResetIterator(&it);
    return count;
}

/* The size is tracked on every mutation instead of being computed by walking
 * the buckets. Drive the set through random adds, updates, removals and
 * partial expirations (crossing SINGLE/VECTOR/RAX and HT time buckets) and
 * verify the tracked size against the expected count and a full iteration. */
TEST_F(VsetTest, TestVsetSizeTracking) {
    srand(42);
    vset set;
    vsetInit(&set);
    ASSERT_EQ(vsetSize(&set), (size_t)0);

    for (int round = 0; round < 3; round++) {
        /* grow through SINGLE -> VECTOR -> RAX, with a clustered expiry to create HT buckets */
        for (int i = 0; i < 3000; i++) {
            if (i % 3 == 0)
                insert_mock_entry_with_expiry(&set, 5000);
            else
                insert_mock_entry(&set);
            if (i < 200) {
                ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count);
            }
        }
        ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count);

        /* mixed mutations, updates may move entries across buckets */
        for (int i = 0; i < 5000; i++) {
            switch (rand() % 3) {
            case 0: insert_mock_entry(&set); break;
            case 1: update_mock_entry(&set); break;
            case 2: remove_mock_entry(&set); break;
            }
        }
        ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count);
        ASSERT_EQ(vsetSize(&set), count_by_iteration(&set));

        /* partial expiration bounded by max_count */
        mstime_t now = 6000;
        size_t before = vsetSize(&set);
        size_t removed = vsetRemoveExpired(&set, mockGetExpiry, mock_entry_expire, now, 100, &now);
        ASSERT_LE(removed, (size_t)100);
        ASSERT_EQ(vsetSize(&set), before - removed);
        ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count);

        /* tracked -> untracked removes, untracked -> tracked adds */
        if (mock_entry_count > 0) {
            mock_entry *e = mock_entries[mock_entry_count - 1];
            ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, e, NULL, mockGetExpiry(e), -1));
            ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count - 1);
            ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, NULL, e, -1, mockGetExpiry(e)));
            ASSERT_EQ(vsetSize(&set), (size_t)mock_entry_count);
        }

        /* remove everything one by one down to NONE */
        while (mock_entry_count > 0) remove_mock_entry(&set);
        ASSERT_EQ(vsetSize(&set), (size_t)0);
        ASSERT_TRUE(vsetIsEmpty(&set));

        /* clear resets the size and the set is reusable */
        for (int i = 0; i < 500; i++) insert_mock_entry(&set);
        vsetClear(&set);
        ASSERT_EQ(vsetSize(&set), (size_t)0);
        free_mock_entries();
    }

    /* release then re-init */
    for (int i = 0; i < 10; i++) insert_mock_entry(&set);
    vsetRelease(&set);
    ASSERT_FALSE(vsetIsValid(&set));
    vsetInit(&set);
    ASSERT_EQ(vsetSize(&set), (size_t)0);
    vsetRelease(&set);
}

/* Exercises vsetEstimatedEarliestExpiry() across every reachable bucket
 * encoding: NONE, SINGLE, VECTOR, and RAX (both a single time-bucket and
 * multiple time-buckets).
 *
 * Note on RAX: the estimate is the timestamp of the earliest time-bucket
 * (the entry's expiry rounded up to a bucket-interval boundary), not the
 * exact entry expiry. raxSeek("^") already positions the iterator on the
 * smallest key and populates it.key, so the RAX case reads the earliest
 * bucket directly.
 *
 * A top-level HT bucket is intentionally not tested: vsetAddEntry() always
 * wraps an over-full vector into a RAX (HT exists only as a rax sub-bucket),
 * and shrinkRaxBucketIfPossible() never collapses a rax to a bare HT, so a
 * top-level HT set is unreachable. */
TEST_F(VsetTest, TestVsetEstimatedEarliestExpiry) {
    /* Bucket keys round an expiry up to a bucket-interval boundary, so a
     * RAX bucket's timestamp lies within VOLATILESET_BUCKET_INTERVAL_MAX of
     * the entries' expiry. vset.h does not export that constant, so mirror it
     * here (white-box). */
    const long long BUCKET_MAX = 1LL << 13; /* VOLATILESET_BUCKET_INTERVAL_MAX */

    /* --- VSET_BUCKET_NONE: empty set returns -1 --- */
    {
        vset set;
        vsetInit(&set);
        ASSERT_TRUE(vsetIsEmpty(&set));
        ASSERT_EQ(vsetEstimatedEarliestExpiry(&set, mockGetExpiry), -1);
        vsetRelease(&set);
    }

    /* --- VSET_BUCKET_SINGLE: returns the sole entry's exact expiry --- */
    {
        vset set;
        vsetInit(&set);
        mock_entry *e = mockCreateEntry("only", 12345LL);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e));
        ASSERT_EQ(vsetEstimatedEarliestExpiry(&set, mockGetExpiry), 12345LL);
        vsetRelease(&set);
        mockFreeEntry(e);
    }

    /* --- VSET_BUCKET_VECTOR: returns the earliest (sorted index 0) expiry,
     * regardless of insertion order. Stays a vector while < 128 entries. --- */
    {
        vset set;
        vsetInit(&set);
        const long long expiries[] = {500, 100, 300, 700, 200};
        const int n = (int)(sizeof(expiries) / sizeof(expiries[0]));
        mock_entry *entries[n];
        for (int i = 0; i < n; i++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "v_%d", i);
            entries[i] = mockCreateEntry(buf, expiries[i]);
            ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
        }
        /* 100 is the minimum -> exact expiry returned for a vector. */
        ASSERT_EQ(vsetEstimatedEarliestExpiry(&set, mockGetExpiry), 100LL);
        vsetRelease(&set);
        for (int i = 0; i < n; i++) mockFreeEntry(entries[i]);
    }

    /* --- VSET_BUCKET_RAX, single time-bucket: > 127 entries with the same
     * expiry force a vector -> RAX conversion (one HT sub-bucket). The
     * estimate is the earliest bucket's timestamp: the bucket key rounds the
     * expiry up to a bucket-interval boundary, so it lies in
     * [expiry, expiry + BUCKET_MAX]. With the raxNext() bug it instead reads
     * an unpopulated key (typically 0), which fails the lower bound. --- */
    {
        vset set;
        vsetInit(&set);
        const long long expiry = 1000LL;
        const int n = 200;
        mock_entry *entries[n];
        for (int i = 0; i < n; i++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "r_%d", i);
            entries[i] = mockCreateEntry(buf, expiry);
            ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
        }
        long long est = vsetEstimatedEarliestExpiry(&set, mockGetExpiry);
        ASSERT_GE(est, expiry);
        ASSERT_LE(est, expiry + BUCKET_MAX);
        vsetRelease(&set);
        for (int i = 0; i < n; i++) mockFreeEntry(entries[i]);
    }

    /* --- VSET_BUCKET_RAX, multiple time-buckets: the estimate must come from
     * the EARLIEST bucket, proving raxSeek("^") + raxNext() selects the
     * smallest key (not a later one or garbage). --- */
    {
        vset set;
        vsetInit(&set);
        const long long early = 1000LL;
        const long long late = 100LL * 1000 * 1000; /* a far later, distinct bucket */
        const int n_each = 128;                     /* force RAX */
        mock_entry *entries[2 * n_each];
        int idx = 0;
        /* Insert the LATE bucket first to ensure ordering is by key, not by
         * insertion order. */
        for (int i = 0; i < n_each; i++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "late_%d", i);
            entries[idx] = mockCreateEntry(buf, late);
            ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[idx]));
            idx++;
        }
        for (int i = 0; i < n_each; i++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "early_%d", i);
            entries[idx] = mockCreateEntry(buf, early);
            ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[idx]));
            idx++;
        }
        long long est = vsetEstimatedEarliestExpiry(&set, mockGetExpiry);
        /* Must reflect the early bucket, not the late one. */
        ASSERT_GE(est, early);
        ASSERT_LE(est, early + BUCKET_MAX);
        ASSERT_LT(est, late);
        vsetRelease(&set);
        for (int i = 0; i < idx; i++) mockFreeEntry(entries[i]);
    }
}

TEST_F(VsetTest, TestVsetLargeBatchSameExpiry) {
    vset set;
    vsetInit(&set);

    const long long expiry_time = 1000LL;
    const int total_entries = 200;

    mock_entry **entries = (mock_entry **)zmalloc(sizeof(mock_entry *) * total_entries);
    ASSERT_NE(entries, nullptr);

    for (int i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "entry_%d", i);
        entries[i] = mockCreateEntry(key_buf, expiry_time);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }

    ASSERT_FALSE(vsetIsEmpty(&set));

    vsetIterator it;
    vsetInitIterator(&set, &it);

    void *entry;
    int count = 0;
    while (vsetNext(&it, &entry)) {
        ASSERT_NE(entry, nullptr);
        count++;
    }
    ASSERT_EQ(count, total_entries);

    vsetResetIterator(&it);
    vsetRelease(&set);

    for (int i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
    zfree(entries);
}

TEST_F(VsetTest, TestVsetLargeBatchUpdateEntrySameExpiry) {
    vset set;
    vsetInit(&set);

    const long long expiry_time = 1000LL;
    const unsigned int total_entries = 1000;

    mock_entry *entries[total_entries];

    for (unsigned int i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "entry_%d", i);
        entries[i] = mockCreateEntry(key_buf, expiry_time);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_FALSE(vsetIsEmpty(&set));

    for (unsigned int i = 0; i < total_entries; i++) {
        mock_entry *old_entry = entries[i];
        entries[i] = mockEntryUpdate(entries[i], expiry_time);
        ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, old_entry, entries[i], expiry_time, expiry_time));
    }

    for (unsigned int i = 0; i < total_entries; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
    }

    ASSERT_TRUE(vsetIsEmpty(&set));

    for (unsigned int i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
}

TEST_F(VsetTest, TestVsetLargeBatchUpdateEntryMultipleExpiries) {
    const unsigned int total_entries = 1000;

    vset set;
    vsetInit(&set);

    mock_entry *entries[total_entries];

    for (unsigned int i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "entry_%d", i);
        long long expiry_time = rand() % 10000;
        entries[i] = mockCreateEntry(key_buf, expiry_time);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_FALSE(vsetIsEmpty(&set));

    for (unsigned int i = 0; i < total_entries; i++) {
        mock_entry *old_entry = entries[i];
        long long old_expiry = entryGetExpiry(entries[i]);
        long long new_expiry = old_expiry + rand() % 100000;
        entries[i] = mockEntryUpdate(entries[i], new_expiry);
        ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, old_entry, entries[i], old_expiry, new_expiry));
    }

    for (unsigned int i = 0; i < total_entries; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
    }

    ASSERT_TRUE(vsetIsEmpty(&set));

    for (unsigned int i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
}

TEST_F(VsetTest, TestVsetIterateMultipleExpiries) {
    const unsigned int total_entries = 5;

    vset set;
    vsetInit(&set);

    mock_entry *entries[total_entries];

    for (unsigned int i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "entry_%d", i);
        long long expiry_time = rand() % 10000;
        entries[i] = mockCreateEntry(key_buf, expiry_time);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }

    vsetIterator it;
    vsetInitIterator(&set, &it);

    int found[5] = {0};
    int total = 0;

    void *entry;
    while (vsetNext(&it, &entry)) {
        ASSERT_NE(entry, nullptr);
        mock_entry *e = (mock_entry *)entry;

        for (int i = 0; i < 5; i++) {
            if (strcmp(entryGetField(e), entryGetField(entries[i])) == 0) {
                found[i] = 1;
                break;
            }
        }
        total++;
    }

    ASSERT_EQ(total, 5);

    for (int i = 0; i < 5; i++) {
        ASSERT_TRUE(found[i]);
    }

    vsetResetIterator(&it);
    vsetRelease(&set);
    for (int i = 0; i < 5; i++) mockFreeEntry(entries[i]);
}

TEST_F(VsetTest, TestVsetAddAndRemoveAll) {
    vset set;
    vsetInit(&set);

    const int total_entries = 130;
    mock_entry *entries[total_entries];
    long long expiry = 5000;

    for (int i = 0; i < total_entries; i++) {
        char key[32];
        snprintf(key, sizeof(key), "key_%d", i);
        entries[i] = mockCreateEntry(key, expiry);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }

    for (int i = 0; i < total_entries; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
        mockFreeEntry(entries[i]);
    }

    ASSERT_TRUE(vsetIsEmpty(&set));
    vsetRelease(&set);
}

TEST_F(VsetTest, TestVsetRemoveExpireShrink) {
    vset set;
    vsetInit(&set);

    const long long expiry_time = 1000LL;
    const size_t total_entries = 200;

    for (size_t i = 0; i < total_entries; i++) {
        insert_mock_entry_with_expiry(&set, expiry_time);
    }

    ASSERT_FALSE(vsetIsEmpty(&set));
    mstime_t now = expiry_time + 10000;
    size_t count = vsetRemoveExpired(&set, mockGetExpiry, mock_entry_expire, now, mock_entry_count - 1, &now);

    ASSERT_EQ(count, total_entries - 1);

    ASSERT_FALSE(vsetIsEmpty(&set));

    ASSERT_EQ(vsetRemoveExpired(&set, mockGetExpiry, mock_entry_expire, now, mock_entry_count, &now), 1u);

    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
}

/* Regression test for the HT-bucket-size-1 invariant violation.
 *
 * vsetBucketRemoveExpired_HASHTABLE() drains an HT-encoded time-bucket up to
 * a caller-supplied quota but only collapses the bucket when it becomes
 * fully empty -- it never downgrades HT -> SINGLE when a single entry
 * survives. This mirrors the production active-expire path
 * (dbReclaimExpiredFields -> hashTypeDeleteExpiredFields -> vsetRemoveExpired),
 * whose per-key quota can stop one entry short of draining the bucket.
 *
 * Once an HT bucket is left holding exactly one entry, removing that entry
 * through the *normal* removal path (vsetRemoveEntry -> removeFromBucket_HASHTABLE,
 * the same path HDEL and a cross-bucket HSETEX update take) deletes the sole
 * entry and trips:
 *
 *     assert(hashtableSize(ht) > 0);   // vset.c, removeFromBucket_HASHTABLE
 *
 * because the size goes 1 -> 0. The production crash hit this via
 * hsetexCommand -> hashTypeSet -> hashTypeTrackUpdateEntry -> vsetUpdateEntry
 * -> vsetBucketUpdateEntry_RAX -> removeEntryFromRaxBucket -> removeFromBucket_HASHTABLE.
 *
 * This test reproduces the precondition deterministically (no timing race):
 * fill one time-bucket past the VECTOR->HT threshold, expire all but one
 * entry, then remove the survivor via vsetRemoveEntry. */
TEST_F(VsetTest, TestVsetRemoveExpiredLeavesHtBucketSizeOne) {
    vset set;
    vsetInit(&set);

    /* 200 > VOLATILESET_VECTOR_BUCKET_MAX_SIZE (127): same expiry forces a
     * single time-bucket that converts to HT encoding. */
    const long long expiry_time = 1000LL;
    const size_t total_entries = 200;

    for (size_t i = 0; i < total_entries; i++) {
        insert_mock_entry_with_expiry(&set, expiry_time);
    }
    ASSERT_FALSE(vsetIsEmpty(&set));

    /* Active-expire style drain that stops one entry short of empty,
     * exactly as the per-key quota does in dbReclaimExpiredFields. This
     * leaves the HT bucket holding a single entry. */
    mstime_t now = expiry_time + 10000;
    size_t count = vsetRemoveExpired(&set, mockGetExpiry, mock_entry_expire, now, mock_entry_count - 1, &now);
    ASSERT_EQ(count, total_entries - 1);
    ASSERT_FALSE(vsetIsEmpty(&set));
    ASSERT_EQ((size_t)mock_entry_count, 1u);

    /* Remove the lone survivor through the normal removal path. With the
     * bug present this hits removeFromBucket_HASHTABLE on a size-1 HT
     * bucket and aborts on assert(hashtableSize(ht) > 0). With the fix
     * (downgrade HT -> SINGLE when one entry remains during expiry) this
     * succeeds and empties the set. */
    mock_entry *survivor = mock_entries[0];
    ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, survivor));
    mockFreeEntry(survivor);
    mock_entries[0] = mock_entries[--mock_entry_count];

    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
}

/* Regression test for signed-overflow in the bucket-timestamp math.
 *
 * get_bucket_ts()/get_max_bucket_ts() round an expiry up to the next
 * 16ms / 8192ms window boundary via `(expiry & ~(INTERVAL-1)) + INTERVAL`.
 * For any expiry inside the top 8192ms window below 2^63 this addition
 * overflows signed long long and wraps negative. The negative value is then
 * used as a RAX bucket key; because RAX keys are compared as unsigned
 * big-endian bytes it sorts *after* every real timestamp, and when a full
 * VECTOR bucket is forced to split, findSplitPosition() returns a positive
 * target while the poisoned bucket_ts is negative, tripping:
 *
 *     assert(target_bucket_ts < bucket_ts);   // vset.c, splitBucketIfPossible
 *
 * Recipe (mirrors the HPEXPIREAT repro): fill one over-2^63 max-window bucket
 * with 126 entries at timestamp A and 1 at a later sub-window B, so the VECTOR
 * holds 127 entries spanning two 16ms sub-windows, then add a 128th entry. The
 * 128th tips the VECTOR over its size limit and forces the vector->rax
 * conversion + split that overflows. Aborts without the fix; with the fix
 * (saturating get_bucket_ts/get_max_bucket_ts) it succeeds. */
TEST_F(VsetTest, TestVsetLargeExpiryBucketOverflow) {
    vset set;
    vsetInit(&set);

    /* A = 2^63 - 8192 (start of the last 8192ms window); B = A + 8000 (same
     * 8192ms window, a different 16ms sub-window). Both are <= LLONG_MAX. */
    const long long A = 9223372036854767616LL; /* 2^63 - 8192 */
    const long long B = 9223372036854775616LL; /* 2^63 - 192  */
    const long long SMALL = 100LL;             /* tiny TTL; must iterate first */
    const long long MAXTS = LLONG_MAX;         /* highest TTL HPEXPIREAT accepts */

    const int total_entries = 131;
    mock_entry *entries[total_entries];
    int n = 0;

    /* 126 entries at A. */
    for (int i = 0; i < 126; i++) {
        char key[32];
        snprintf(key, sizeof(key), "a_%d", i);
        entries[n] = mockCreateEntry(key, A);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
        n++;
    }
    /* 1 entry at B -> the VECTOR now holds 127 entries across two sub-windows. */
    entries[n] = mockCreateEntry("b_0", B);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
    n++;

    /* 128th entry at A: tips the VECTOR past 127 and forces the vector->rax
     * conversion + split. This is the operation that aborts without the fix. */
    entries[n] = mockCreateEntry("a_last", A);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
    n++;

    /* A tiny-TTL entry, added LAST. After the fix the huge-TTL entries live in
     * the saturated LLONG_MAX bucket (the largest RAX key), so this small
     * entry must sort into an earlier bucket and be scanned FIRST. This guards
     * against the overflow re-inverting scan order (a negative/overflowed key
     * would sort the huge-TTL bucket *before* this one). */
    entries[n] = mockCreateEntry("small", SMALL);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
    n++;

    /* Two entries at exactly LLONG_MAX. get_bucket_ts(LLONG_MAX) ==
     * get_max_bucket_ts(LLONG_MAX) == LLONG_MAX, so their bucket key equals
     * their own expiry -- the one value where the exclusive-end invariant
     * (expiry < bucket_ts) cannot hold. findBucket() seeks strictly-greater-
     * than the expiry, so once the first LLONG_MAX bucket exists the second
     * insert must still resolve it via the inclusive terminal-bucket probe;
     * without it the second insert raxInsert()s over the first (old=NULL) and
     * silently drops it, so the count comes up one short (130, not 131). */
    entries[n] = mockCreateEntry("max_0", MAXTS);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
    n++;
    entries[n] = mockCreateEntry("max_1", MAXTS);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[n]));
    n++;

    ASSERT_EQ(n, total_entries);

    /* Every entry must be iterable, and the tiny-TTL entry must be scanned
     * first: buckets are walked in ascending bucket_ts order, so its earlier
     * bucket precedes the huge-TTL bucket. Order *within* a bucket is not
     * guaranteed (HT buckets are unordered), so we only assert this
     * cross-bucket property. */
    vsetIterator it;
    vsetInitIterator(&set, &it);
    void *entry;
    int count = 0;
    while (vsetNext(&it, &entry)) {
        ASSERT_NE(entry, nullptr);
        if (count == 0) {
            ASSERT_EQ(mockGetExpiry(entry), SMALL);
        } /* earliest bucket first */
        count++;
    }
    ASSERT_EQ(count, total_entries);
    vsetResetIterator(&it);

    /* Remove every entry, last to first. This exercises findBucket() on the
     * remove path for all expiries -- including the two LLONG_MAX entries,
     * which resolve only through the inclusive terminal-bucket probe (without
     * it removeFromBucket_RAX trips serverAssert(bucket != VSET_NONE_BUCKET_PTR)).
     * The set must be empty afterwards. */
    for (int i = n - 1; i >= 0; i--) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    for (int i = 0; i < total_entries; i++) mockFreeEntry(entries[i]);
}

TEST_F(VsetTest, TestVsetDefrag) {
    srand(time(nullptr));

    vset set;
    vsetInit(&set);

    /* defrag empty set */
    ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);

    /* defrag when single entry */
    insert_mock_entry(&set);
    ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);

    /* defrag when vector */
    for (int i = 0; i < 127 - 1; i++)
        insert_mock_entry(&set);
    ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);

    long long expiry = rand() % 10000 + 100;
    for (int i = 0; i < 127 * 2; i++) {
        insert_mock_entry_with_expiry(&set, expiry);
    }
    ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);

    size_t cursor = 0;
    for (int i = 0; i < 100000; i++) {
        if (i % 100 == 0)
            cursor = defrag_vset(&set, cursor, 100);
        insert_mock_entry_with_expiry(&set, expiry);
    }
    ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);

    vsetRelease(&set);
}

/* A set with more than 127 entries and distinct expiries is a RAX of buckets.
 * vsetScanDefrag then walks it over several calls with a static cursor. Drive
 * the whole walk with activeDefragAlloc, the callback the index defrag stage
 * passes, and check that the walk ends and no entry moved. */
TEST_F(VsetTest, TestVsetDefragWalkRaxKeepsEntries) {
    static const int n = 3000;
    vset set;
    vsetInit(&set);
    for (int i = 0; i < n; i++) insert_mock_entry(&set);
    ASSERT_EQ(vsetSize(&set), (size_t)n);

    size_t cursor = 0;
    size_t steps = 0;
    do {
        cursor = vsetScanDefrag(&set, cursor, activeDefragAlloc);
        steps++;
    } while (cursor != 0 && steps < 1000000);
    EXPECT_EQ(cursor, 0u);
    /* One call only would mean a single bucket, which is not the RAX case. */
    EXPECT_GT(steps, 1u);

    /* Same size, and every inserted entry is still in the set as the same pointer. */
    ASSERT_EQ(vsetSize(&set), (size_t)n);
    void **got = (void **)zcalloc(sizeof(void *) * n);
    vsetIterator it;
    vsetInitIterator(&set, &it);
    void *entry;
    int count = 0;
    while (vsetNext(&it, &entry)) {
        if (count < n) got[count] = entry;
        count++;
    }
    EXPECT_EQ(count, n);
    for (int i = 0; i < n; i++) {
        bool found = false;
        for (int j = 0; j < n && !found; j++) found = (got[j] == (void *)mock_entries[i]);
        EXPECT_TRUE(found) << "entry " << i << " is missing or moved after the defrag walk";
    }
    zfree(got);
    vsetRelease(&set);
}

TEST_F(VsetTest, TestVsetFuzzer) {
    srand(time(nullptr));

    vset set;
    vsetInit(&set);

    for (int i = 0; i < 100000; i++) {
        int op = rand() % 5;
        switch (op) {
        case 0:
        case 1:
            insert_mock_entry(&set);
            break;
        case 2:
            update_mock_entry(&set);
            break;
        case 3:
            remove_mock_entry(&set);
            break;
        case 4:
            ASSERT_EQ(defrag_vset(&set, 0, 0), 0u);
            break;
        }

        if (i % 100 == 0) {
            mstime_t now = rand() % 10000;
            expire_mock_entries(&set, now);
        }
    }
    /* now expire all the entries and check that we have no entries left */
    expire_mock_entries(&set, LLONG_MAX);
    ASSERT_TRUE(vsetIsEmpty(&set) && mock_entry_count == 0);
    vsetRelease(&set);
}

TEST_F(VsetTest, TestVsetMemUsage) {
    vset set;

    /* NONE: memory usage should be 0 */
    vsetInit(&set);
    ASSERT_EQ(vsetMemUsage(&set), 0u);

    /* SINGLE: memory usage should be 0 (entry pointer stored inline) */
    insert_mock_entry_with_expiry(&set, 100);
    ASSERT_EQ(vsetMemUsage(&set), 0u);

    /* VECTOR: second entry forces SINGLE → VECTOR, memory now non-zero */
    insert_mock_entry_with_expiry(&set, 200);
    ASSERT_GT(vsetMemUsage(&set), 0u);

    vsetRelease(&set);

    /* RAX with one bucket: 200 entries all with same expiry time
     * overflow the VECTOR limit (127) and land in a single HT-encoded
     * time bucket inside the RAX. */
    vsetInit(&set);
    for (int i = 0; i < 200; i++) {
        insert_mock_entry_with_expiry(&set, 1000LL);
    }
    size_t mem_one_bucket = vsetMemUsage(&set);
    ASSERT_GT(mem_one_bucket, 0u);
    vsetRelease(&set);

    /* RAX with multiple buckets: spread entries across many time windows
     * so the RAX holds several distinct time buckets. */
    vsetInit(&set);
    for (int i = 0; i < 200; i++) {
        long long expiry = 1000LL + i * 10000LL;
        insert_mock_entry_with_expiry(&set, expiry);
    }
    size_t mem_multi_bucket = vsetMemUsage(&set);
    ASSERT_GT(mem_multi_bucket, 0u);
    ASSERT_GT(mem_multi_bucket, mem_one_bucket);

    vsetRelease(&set);
}

TEST_F(VsetTest, TestVsetClear) {
    vset set;
    vsetInit(&set);

    /* Clear an already-empty set: should be safe and leave it empty */
    vsetClear(&set);
    ASSERT_TRUE(vsetIsEmpty(&set));

    /* Clear a set with a couple of entries */
    mock_entry *e1 = mockCreateEntry("clear_key1", 100);
    mock_entry *e2 = mockCreateEntry("clear_key2", 200);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e1));
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e2));
    ASSERT_FALSE(vsetIsEmpty(&set));
    vsetClear(&set);
    ASSERT_TRUE(vsetIsEmpty(&set));

    /* Entries survive clear — the vset only holds references,
     * the caller still owns and is responsible for the entry objects. */
    ASSERT_EQ(mockGetExpiry(e1), 100);
    ASSERT_EQ(mockGetExpiry(e2), 200);
    mockFreeEntry(e1);
    mockFreeEntry(e2);

    /* Clear a set with many entries (RAX encoding) */
    for (int i = 0; i < 200; i++) {
        insert_mock_entry_with_expiry(&set, 1000LL);
    }
    ASSERT_FALSE(vsetIsEmpty(&set));
    vsetClear(&set);
    ASSERT_TRUE(vsetIsEmpty(&set));

    /* vsetRelease makes vsetIsValid return false */
    ASSERT_TRUE(vsetIsValid(&set));
    vsetRelease(&set);
    ASSERT_FALSE(vsetIsValid(&set));
}

TEST_F(VsetTest, TestVsetIsValid) {
    /* Uninitialized (zeroed stack) set is invalid */
    vset set;
    memset(&set, 0, sizeof(set));
    ASSERT_FALSE(vsetIsValid(&set));

    /* vsetInit produces a valid set */
    vsetInit(&set);
    ASSERT_TRUE(vsetIsValid(&set));

    /* A populated set is still valid */
    mock_entry *e1 = mockCreateEntry("valid_key1", 100);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, e1));
    ASSERT_TRUE(vsetIsValid(&set));

    /* Released set is invalid */
    vsetRelease(&set);
    ASSERT_FALSE(vsetIsValid(&set));

    /* Re-initialized after release is valid again */
    vsetInit(&set);
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    mockFreeEntry(e1);
}

/* Returns 0 for every entry. Used to prove that vsetRemoveEntryWithExpiry
 * locates the entry with the explicit expiry, not with getExpiry(entry). */
static long long mockGetZeroExpiry(const void *entry) {
    (void)entry;
    return 0;
}

TEST_F(VsetTest, TestVsetRemoveEntryWithExplicitExpiryAcrossBuckets) {
    vset set;
    vsetInit(&set);

    const int total_entries = 300;
    mock_entry **entries = (mock_entry **)zmalloc(sizeof(mock_entry *) * total_entries);
    ASSERT_NE(entries, nullptr);

    /* Spread the expiries so the set holds SINGLE, VECTOR and RAX buckets. */
    for (int i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "explicit_%d", i);
        long long expiry = (i < 100) ? 1000LL : (1000LL + (long long)i * 50000LL);
        entries[i] = mockCreateEntry(key_buf, expiry);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_EQ(vsetSize(&set), (size_t)total_entries);

    for (int i = 0; i < total_entries; i++) {
        long long expiry = mockGetExpiry(entries[i]);
        ASSERT_TRUE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, entries[i], expiry));
        ASSERT_EQ(vsetSize(&set), (size_t)(total_entries - i - 1));
        ASSERT_TRUE(vsetIsValid(&set));
    }
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    for (int i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
    zfree(entries);
}

/* Two far-apart expiry buckets of EXPLICIT_BUCKET_SIZE entries each. With two
 * buckets the top-level set is RAX, so the expiry selects a bucket by lookup. */
#define EXPLICIT_BUCKET_SIZE 128
#define EXPLICIT_EARLY_EXPIRY 1000LL
#define EXPLICIT_LATE_EXPIRY 100000000LL

static void mockFillTwoRaxBuckets(vset *set, mock_entry **entries) {
    for (int i = 0; i < EXPLICIT_BUCKET_SIZE; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "explicit_early_%d", i);
        entries[i] = mockCreateEntry(buf, EXPLICIT_EARLY_EXPIRY);
        ASSERT_TRUE(vsetAddEntry(set, mockGetExpiry, entries[i]));
    }
    for (int i = 0; i < EXPLICIT_BUCKET_SIZE; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "explicit_late_%d", i);
        entries[EXPLICIT_BUCKET_SIZE + i] = mockCreateEntry(buf, EXPLICIT_LATE_EXPIRY);
        ASSERT_TRUE(vsetAddEntry(set, mockGetExpiry, entries[EXPLICIT_BUCKET_SIZE + i]));
    }
}

TEST_F(VsetTest, TestVsetRemoveEntryWithExplicitExpiryIgnoresGetExpiry) {
    vset set;
    vsetInit(&set);

    mock_entry *entries[2 * EXPLICIT_BUCKET_SIZE];
    mockFillTwoRaxBuckets(&set, entries);
    ASSERT_EQ(vsetSize(&set), (size_t)(2 * EXPLICIT_BUCKET_SIZE));

    /* entries[EXPLICIT_BUCKET_SIZE] sits in the late bucket. getExpiry reports 0,
     * which names no bucket, so only the explicit expiry can find it. */
    mock_entry *e = entries[EXPLICIT_BUCKET_SIZE];
    ASSERT_TRUE(vsetRemoveEntryWithExpiry(&set, mockGetZeroExpiry, e, EXPLICIT_LATE_EXPIRY));
    ASSERT_EQ(vsetSize(&set), (size_t)(2 * EXPLICIT_BUCKET_SIZE - 1));
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    for (int i = 0; i < 2 * EXPLICIT_BUCKET_SIZE; i++) mockFreeEntry(entries[i]);
}

TEST_F(VsetTest, TestVsetRemoveEntryWithWrongExplicitExpiryLeavesSetUnchanged) {
    vset set;
    vsetInit(&set);

    mock_entry *entries[2 * EXPLICIT_BUCKET_SIZE];
    mockFillTwoRaxBuckets(&set, entries);

    /* entries[0] was inserted under the early expiry. The late expiry names an
     * existing, different bucket, so the lookup succeeds and the entry is not in it. */
    mock_entry *e = entries[0];
    ASSERT_FALSE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, e, EXPLICIT_LATE_EXPIRY));
    ASSERT_EQ(vsetSize(&set), (size_t)(2 * EXPLICIT_BUCKET_SIZE));
    ASSERT_TRUE(vsetIsValid(&set));

    /* The entry is still there and is removable with its real expiry. */
    ASSERT_TRUE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, e, EXPLICIT_EARLY_EXPIRY));
    ASSERT_EQ(vsetSize(&set), (size_t)(2 * EXPLICIT_BUCKET_SIZE - 1));
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    for (int i = 0; i < 2 * EXPLICIT_BUCKET_SIZE; i++) mockFreeEntry(entries[i]);
}

TEST_F(VsetTest, TestVsetRemoveEntryWithExplicitExpiryNotPresent) {
    vset set;
    vsetInit(&set);

    mock_entry *present = mockCreateEntry("present", 1000LL);
    mock_entry *missing = mockCreateEntry("missing", 1000LL);
    ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, present));

    /* Same expiry bucket, but the entry was never added. */
    ASSERT_FALSE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, missing, 1000LL));
    ASSERT_EQ(vsetSize(&set), (size_t)1);
    ASSERT_TRUE(vsetIsValid(&set));

    ASSERT_TRUE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, present, 1000LL));
    ASSERT_EQ(vsetSize(&set), (size_t)0);

    vsetRelease(&set);
    mockFreeEntry(present);
    mockFreeEntry(missing);
}

TEST_F(VsetTest, TestVsetRemoveEntryWithExplicitExpiryNotPresentRax) {
    vset set;
    vsetInit(&set);

    mock_entry *entries[2 * EXPLICIT_BUCKET_SIZE];
    mockFillTwoRaxBuckets(&set, entries);

    /* Early bucket exists, but this entry was never added to it. */
    mock_entry *missing = mockCreateEntry("explicit_never_added", EXPLICIT_EARLY_EXPIRY);
    ASSERT_FALSE(vsetRemoveEntryWithExpiry(&set, mockGetExpiry, missing, EXPLICIT_EARLY_EXPIRY));
    ASSERT_EQ(vsetSize(&set), (size_t)(2 * EXPLICIT_BUCKET_SIZE));
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    for (int i = 0; i < 2 * EXPLICIT_BUCKET_SIZE; i++) mockFreeEntry(entries[i]);
    mockFreeEntry(missing);
}

/* ---- Straddling RAX front bucket: a due entry is removed, a future one is not ----
 *
 * The front bucket of a RAX set is keyed by its window end, which is up to
 * 8192 ms after the entries it holds. Each test below puts `now` inside the
 * front window [16384, 24576), so the front key is > now while some entries
 * in that bucket are <= now. The expiry callback records what it removes and
 * does not assert, so a wrong removal fails a check and does not abort the
 * test binary. */
#define STRADDLE_NOW 17385LL
#define STRADDLE_DUE 17384LL     /* <= STRADDLE_NOW */
#define STRADDLE_FUTURE 17387LL  /* > STRADDLE_NOW, same 16 ms bin as STRADDLE_DUE */
#define STRADDLE_LATER 17400LL   /* > STRADDLE_NOW, a different 16 ms bin */
#define STRADDLE_FAR 100000000LL /* a later RAX bucket; > 127 entries force RAX */
#define STRADDLE_MAX_REMOVED 256

static mock_entry *straddle_removed[STRADDLE_MAX_REMOVED];
static int straddle_removed_count = 0;
static int straddle_removed_bad = 0;

static int straddle_collect_expire(void *entry, void *ctx) {
    long long now = *(long long *)ctx;
    if (mockGetExpiry(entry) > now) straddle_removed_bad++;
    if (straddle_removed_count < STRADDLE_MAX_REMOVED) straddle_removed[straddle_removed_count] = (mock_entry *)entry;
    straddle_removed_count++;
    return 1;
}

static bool straddle_was_removed(const mock_entry *e) {
    int n = straddle_removed_count < STRADDLE_MAX_REMOVED ? straddle_removed_count : STRADDLE_MAX_REMOVED;
    for (int i = 0; i < n; i++) {
        if (straddle_removed[i] == e) return true;
    }
    return false;
}

static void straddle_reset(void) {
    straddle_removed_count = 0;
    straddle_removed_bad = 0;
}

/* Adds n entries with the given expiry, recording them in entries[*idx...]. */
static void straddle_add(vset *set, mock_entry **entries, int *idx, const char *prefix, int n, long long expiry) {
    for (int i = 0; i < n; i++) {
        char buf[48];
        snprintf(buf, sizeof(buf), "%s_%d", prefix, i);
        entries[*idx] = mockCreateEntry(buf, expiry);
        ASSERT_TRUE(vsetAddEntry(set, mockGetExpiry, entries[*idx]));
        (*idx)++;
    }
}

static void straddle_free(mock_entry **entries, int n) {
    for (int i = 0; i < n; i++) mockFreeEntry(entries[i]);
}

/* RAX set, front window contains now, one due and one future entry.
 * max_count 1 removes only the due entry. A later call with a larger max_count
 * must not take the future entry. */
TEST_F(VsetTest, TestVsetRaxStraddlingFrontRemovesOnlyDueEntry) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[129];
    int idx = 0;
    straddle_add(&set, entries, &idx, "far", 127, STRADDLE_FAR);
    straddle_add(&set, entries, &idx, "due", 1, STRADDLE_DUE);
    straddle_add(&set, entries, &idx, "fut", 1, STRADDLE_FUTURE);
    ASSERT_EQ(vsetSize(&set), (size_t)129);
    ASSERT_TRUE(vsetIsValid(&set));

    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1, &now);
    ASSERT_EQ(removed, (size_t)1);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(straddle_was_removed(entries[127]));
    ASSERT_FALSE(straddle_was_removed(entries[128]));
    ASSERT_EQ(vsetSize(&set), (size_t)128);

    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_FALSE(straddle_was_removed(entries[128]));
    ASSERT_EQ(vsetSize(&set), (size_t)128);
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* RAX set, front window contains now, but every entry is in the
 * future. Nothing is removed, and the call returns at once. */
TEST_F(VsetTest, TestVsetRaxStraddlingFrontNoDueEntryRemovesNothing) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[129];
    int idx = 0;
    straddle_add(&set, entries, &idx, "far", 127, STRADDLE_FAR);
    straddle_add(&set, entries, &idx, "fut", 1, STRADDLE_FUTURE);
    straddle_add(&set, entries, &idx, "later", 1, STRADDLE_LATER);
    ASSERT_EQ(vsetSize(&set), (size_t)129);

    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_count, 0);
    ASSERT_EQ(vsetSize(&set), (size_t)129);

    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsValid(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* RAX set whose only bucket is a hashtable (128 entries, all in one
 * 16 ms bin, so the vector cannot split). Half the entries are due and half are
 * in the future. Only the due half may be removed. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontRemovesOnlyDueEntries) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[128];
    for (int i = 0; i < 128; i++) {
        char buf[48];
        snprintf(buf, sizeof(buf), "ht_%d", i);
        long long expiry = (i % 2 == 0) ? STRADDLE_DUE : STRADDLE_FUTURE;
        entries[i] = mockCreateEntry(buf, expiry);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_EQ(vsetSize(&set), (size_t)128);
    ASSERT_TRUE(vsetIsValid(&set));

    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)64);
    ASSERT_EQ(straddle_removed_bad, 0);
    for (int i = 0; i < 128; i++) {
        ASSERT_EQ(straddle_was_removed(entries[i]), (i % 2 == 0));
    }
    ASSERT_EQ(vsetSize(&set), (size_t)64);
    ASSERT_TRUE(vsetIsValid(&set));

    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_bad, 0);

    vsetRelease(&set);
    straddle_free(entries, 128);
}

/* Counts the getter calls, so a test can tell a walk over the entries from a
 * call that returns early. */
static long long straddle_getter_calls = 0;

static long long straddle_counting_get_expiry(const void *entry) {
    straddle_getter_calls++;
    return mockGetExpiry(entry);
}

/* Straddling HT front, nothing due: once the window's HT child is known to hold
 * no due entry, a repeat call with the same now must not walk its entries again.
 * On base every call walks the whole table (one getter call per entry), so the
 * repeat call makes at least 500 getter calls. The fix caches a lower bound. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontNotDueSkipsWalk) {
    vset set;
    vsetInit(&set);
    const int n = 500;
    mock_entry *entries[n];
    int idx = 0;
    straddle_add(&set, entries, &idx, "htnd", n, STRADDLE_FUTURE);
    ASSERT_EQ(vsetSize(&set), (size_t)n);

    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, straddle_counting_get_expiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);

    straddle_reset();
    straddle_getter_calls = 0;
    removed = vsetRemoveExpired(&set, straddle_counting_get_expiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_count, 0);
    ASSERT_LT(straddle_getter_calls, 20LL);
    ASSERT_EQ(vsetSize(&set), (size_t)n);

    /* Once the entries are due, all of them are removed. */
    now = STRADDLE_FUTURE;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)n);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling HT front, the bound is cached as future, then an entry with an
 * earlier expiry in the same window is added. The same child now holds it, so
 * a call at its expiry must remove it, and the future entries must stay. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontInsertLowersBound) {
    vset set;
    vsetInit(&set);
    const int n = 500;
    mock_entry *entries[n + 1];
    int idx = 0;
    straddle_add(&set, entries, &idx, "htlo", n, STRADDLE_FUTURE);

    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);

    /* 16400 is in the same 8192 ms window (its window end is 24576), in an
     * earlier 16 ms bin than STRADDLE_FUTURE. */
    const long long early = 16400LL;
    straddle_add(&set, entries, &idx, "htlo_early", 1, early);
    ASSERT_EQ(vsetSize(&set), (size_t)(n + 1));

    now = early;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)1);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(straddle_was_removed(entries[n]));
    ASSERT_EQ(vsetSize(&set), (size_t)n);

    now = STRADDLE_FUTURE;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)n);
    ASSERT_EQ(straddle_removed_bad, 0);

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling HT front with two expiries in one window. A call that stops at
 * max_count does not finish the walk, so it must not raise the bound. The next
 * call must still reach every due entry, and must not touch the later ones. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontPartialWalkKeepsBound) {
    vset set;
    vsetInit(&set);
    const int n1 = 300;
    const int n3 = 300;
    mock_entry *entries[n1 + n3];
    int idx = 0;
    straddle_add(&set, entries, &idx, "pw_due", n1, STRADDLE_DUE);
    straddle_add(&set, entries, &idx, "pw_later", n3, STRADDLE_LATER);
    ASSERT_EQ(vsetSize(&set), (size_t)(n1 + n3));

    long long now = STRADDLE_DUE;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 100, &now);
    ASSERT_EQ(removed, (size_t)100);
    ASSERT_EQ(straddle_removed_bad, 0);

    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)(n1 - 100));
    ASSERT_EQ(straddle_removed_count, n1 - 100);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_EQ(vsetSize(&set), (size_t)n3);

    now = STRADDLE_LATER;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)n3);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling HT front. The entries with the earliest expiry are removed one by
 * one with vsetRemoveEntry. A stale low bound is safe, so the call at the old
 * minimum must remove nothing, and the call at the later expiry must remove all
 * of the remaining entries. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontRemoveMinimumEntry) {
    vset set;
    vsetInit(&set);
    const int n1 = 200;
    const int n3 = 200;
    mock_entry *entries[n1 + n3];
    int idx = 0;
    straddle_add(&set, entries, &idx, "rm_due", n1, STRADDLE_DUE);
    straddle_add(&set, entries, &idx, "rm_later", n3, STRADDLE_LATER);

    for (int i = 0; i < n1; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
        mockFreeEntry(entries[i]);
        entries[i] = NULL;
    }
    ASSERT_EQ(vsetSize(&set), (size_t)n3);

    long long now = STRADDLE_DUE;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)0);
    ASSERT_EQ(straddle_removed_count, 0);

    now = STRADDLE_LATER;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    ASSERT_EQ(removed, (size_t)n3);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    /* The removed entries were freed above, and the expired ones are still
     * owned by this test (the callback does not free them). */
    for (int i = n1; i < n1 + n3; i++) mockFreeEntry(entries[i]);
}

/* Straddling RAX child VECTOR bucket. The child is kept sorted by expire time, so
 * a due entry inserted after two future entries must still be removed at its
 * expiry, and not wait behind the future entries until the window end. */
TEST_F(VsetTest, TestVsetRaxStraddlingSortedVectorDueAfterFuture) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[130];
    int idx = 0;
    straddle_add(&set, entries, &idx, "far", 127, STRADDLE_FAR);
    straddle_add(&set, entries, &idx, "fut", 2, STRADDLE_LATER);
    straddle_add(&set, entries, &idx, "due", 1, STRADDLE_DUE);
    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    EXPECT_EQ(removed, (size_t)1);
    EXPECT_TRUE(straddle_was_removed(entries[129]));
    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling RAX child VECTOR bucket. An update that moves an entry earlier inside
 * its 16 ms bin must keep the child sorted, or the VECTOR scan, which stops at the
 * first future entry, leaves the moved due entry behind until the window end. */
TEST_F(VsetTest, TestVsetRaxStraddlingVectorInBinUpdateKeepsOrder) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[130];
    int idx = 0;
    straddle_add(&set, entries, &idx, "far", 127, STRADDLE_FAR);
    straddle_add(&set, entries, &idx, "a", 1, 17390LL);
    straddle_add(&set, entries, &idx, "b", 1, 17391LL);
    /* 17391 -> 17384: same 16 ms bin, so the child is updated in place. */
    mock_entry *old = entries[128];
    entries[128] = mockEntryUpdate(old, STRADDLE_DUE);
    ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, old, entries[128], 17391LL, STRADDLE_DUE));
    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    EXPECT_EQ(removed, (size_t)1);
    EXPECT_EQ(straddle_removed_bad, 0);
    EXPECT_TRUE(straddle_was_removed(entries[128]));
    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling RAX child VECTOR bucket. Removing an entry from a child of three or
 * more must keep the order (no swap with the last entry), or a later future entry
 * lands before a due one and the scan stops early. */
TEST_F(VsetTest, TestVsetRaxStraddlingVectorRemoveKeepsOrder) {
    vset set;
    vsetInit(&set);
    mock_entry *entries[131];
    int idx = 0;
    straddle_add(&set, entries, &idx, "far", 127, STRADDLE_FAR);
    straddle_add(&set, entries, &idx, "e1", 1, 17377LL);
    straddle_add(&set, entries, &idx, "e2", 1, 17380LL);
    straddle_add(&set, entries, &idx, "e3", 1, 17390LL);
    ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[127]));
    long long now = STRADDLE_NOW;
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 1000, &now);
    EXPECT_EQ(removed, (size_t)1);
    EXPECT_EQ(straddle_removed_bad, 0);
    EXPECT_TRUE(straddle_was_removed(entries[128]));
    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* Straddling HT front, window started (now is in the window, before its end).
 * 200 entries are due at STRADDLE_DUE and 1000 are due later at STRADDLE_FUTURE.
 * All 1200 are in one 16 ms bin, so the child is a HT bucket that holds due and
 * non-due entries. Calls with max_count 1 at STRADDLE_NOW each remove at most one
 * due entry and stop early. A walk that resumes at its saved cursor visits each
 * entry about once per pass, but a pass skips the due entries that share a bucket
 * with the one it removed, so it takes several passes: the getter total varies with
 * the hash seed, about 2.2n to 5.2n over 1000 runs. A walk that restarts on every
 * call makes about 80n getter calls, so 20n separates the two. A
 * fix that removes nothing before the window end also passes. The removal count
 * during the window is therefore not asserted, only the total after the window
 * end, and that nothing is removed early. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontRepeatedDueCallsBoundedWalk) {
    vset set;
    vsetInit(&set);
    const int n_due = 200;
    const int n_later = 1000;
    const int n = n_due + n_later;
    mock_entry *entries[1200];
    int idx = 0;
    straddle_add(&set, entries, &idx, "rw_due", n_due, STRADDLE_DUE);
    straddle_add(&set, entries, &idx, "rw_later", n_later, STRADDLE_FUTURE);
    ASSERT_EQ(vsetSize(&set), (size_t)n);
    ASSERT_TRUE(vsetIsValid(&set));

    /* The child's 16 ms window ends at 17392, so it is still open here. */
    long long now = STRADDLE_NOW;
    size_t removed = 0;
    straddle_reset();
    straddle_getter_calls = 0;
    for (int iter = 0; iter < 400 && removed < (size_t)n_due; iter++) {
        removed += vsetRemoveExpired(&set, straddle_counting_get_expiry, straddle_collect_expire, now, 1, &now);
    }
    const long long loop_calls = straddle_getter_calls;
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_LT(loop_calls, 20LL * n);

    /* At the window end every remaining entry is due. Drain them all. */
    now = 24576LL;
    for (int k = 0; k < 10 && !vsetIsEmpty(&set); k++) {
        removed += vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 100000, &now);
    }
    ASSERT_EQ(removed, (size_t)n);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* HT child larger than VSET_STRADDLE_WALK_MIN_SIZE (2048) whose 16 ms window
 * (key 16416) ended before now = 20000, so the walk is never gated. Calls with
 * max_count 1 each remove one due entry. The walk resumes where the previous call
 * stopped instead of re-walking the table: the getter total stays under 5 * n. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontLargeChildRepeatedDueCalls) {
    vset set;
    vsetInit(&set);
    const int n_due = 2100;
    const int n_later = 50;
    const int n = n_due + n_later;
    mock_entry *entries[2200];
    int idx = 0;
    straddle_add(&set, entries, &idx, "lg_due", n_due, 16400LL);
    straddle_add(&set, entries, &idx, "lg_later", n_later, 23000LL);
    ASSERT_EQ(vsetSize(&set), (size_t)n);
    ASSERT_TRUE(vsetIsValid(&set));

    long long now = 20000LL;
    size_t removed = 0;
    straddle_reset();
    straddle_getter_calls = 0;
    for (int iter = 0; iter < n + 10 && removed < (size_t)n_due; iter++) {
        removed += vsetRemoveExpired(&set, straddle_counting_get_expiry, straddle_collect_expire, now, 1, &now);
    }
    const long long loop_calls = straddle_getter_calls;
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_EQ(removed, (size_t)n_due);
    ASSERT_LT(loop_calls, 5LL * n);
    ASSERT_EQ(vsetSize(&set), (size_t)n_later);

    /* At the window end the remaining entries are due. Drain them all. */
    now = 24576LL;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 100000, &now);
    ASSERT_EQ(removed, (size_t)n_later);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* HT child larger than VSET_STRADDLE_WALK_MIN_SIZE (2048) whose window straddles
 * now. 128 entries at 24575 make an HT child keyed 24576 (the end of the 8192 ms
 * window); 2100 entries at 16400, 16403, ... then join it, so the child spans the
 * whole window [16384, 24576). Its earliest entry is 16400. While now is inside
 * the window and less than 16400 + VSET_STRADDLE_WALK_SLACK (4096 ms), the child
 * is not walked even though entries are due. Once the earliest entry is overdue
 * by the slack, one call reclaims every due entry, and the window end drains
 * the rest. */
TEST_F(VsetTest, TestVsetRaxStraddlingHashtableFrontLargeChildGatedBySlack) {
    vset set;
    vsetInit(&set);
    const long long win_end = 24576LL;
    const long long min_expiry = 16400LL;
    const long long slack = 4096LL; /* VSET_STRADDLE_WALK_SLACK in vset.c */
    const int n_end = 128;
    const int n_early = 2100;
    const int n = n_end + n_early;
    mock_entry *entries[2228];
    int idx = 0;
    straddle_add(&set, entries, &idx, "gs_end", n_end, win_end - 1);
    for (int i = 0; i < n_early; i++) {
        char buf[48];
        snprintf(buf, sizeof(buf), "gs_early_%d", i);
        entries[idx] = mockCreateEntry(buf, min_expiry + 3LL * i);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[idx]));
        idx++;
    }
    ASSERT_EQ(vsetSize(&set), (size_t)n);
    ASSERT_TRUE(vsetIsValid(&set));

    /* Inside the window, before the slack: entries are due but none is removed,
     * and the child is not walked. */
    long long gated_now[2] = {20000LL, min_expiry + slack - 1};
    for (int k = 0; k < 2; k++) {
        long long now = gated_now[k];
        int due = 0;
        for (int i = 0; i < n; i++) {
            if (mockGetExpiry(entries[i]) <= now) due++;
        }
        ASSERT_GT(due, 0);
        straddle_reset();
        straddle_getter_calls = 0;
        size_t removed = vsetRemoveExpired(&set, straddle_counting_get_expiry, straddle_collect_expire, now, 100000, &now);
        ASSERT_EQ(removed, (size_t)0) << "now=" << now << " due=" << due;
        ASSERT_LT(straddle_getter_calls, 20LL);
        ASSERT_EQ(vsetSize(&set), (size_t)n);
    }

    /* The earliest entry is overdue by the slack, still inside the window: one
     * call reclaims every due entry as a batch. */
    long long now = min_expiry + slack;
    ASSERT_LT(now, win_end);
    int due = 0;
    for (int i = 0; i < n; i++) {
        if (mockGetExpiry(entries[i]) <= now) due++;
    }
    straddle_reset();
    size_t removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 100000, &now);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_EQ(removed, (size_t)due);
    ASSERT_EQ(vsetSize(&set), (size_t)(n - due));

    /* At the window end every remaining entry is due. */
    now = win_end;
    straddle_reset();
    removed = vsetRemoveExpired(&set, mockGetExpiry, straddle_collect_expire, now, 100000, &now);
    ASSERT_EQ(straddle_removed_bad, 0);
    ASSERT_EQ(removed, (size_t)(n - due));
    ASSERT_TRUE(vsetIsEmpty(&set));

    vsetRelease(&set);
    straddle_free(entries, idx);
}

/* An HT-encoded bucket keeps a minimum expiry that bounds every entry in it.
 * When an entry moves earlier within the same window through
 * vsetUpdateEntry(), the bound must drop with it, or vsetEarliestPossibleExpiry()
 * reports a time later than an entry that is actually due. The 200 entries at
 * 1605 fill one bucket past the VECTOR -> HT threshold. Entry 0 then moves to
 * 1601, which is still in the window that starts at 1600. */
TEST_F(VsetTest, TestVsetHtBucketMinLowersOnEarlierUpdate) {
    vset set;
    vsetInit(&set);

    const size_t total_entries = 200;
    mock_entry *entries[200];
    for (size_t i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "ht_min_%zu", i);
        entries[i] = mockCreateEntry(key_buf, 1605LL);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_EQ(vsetEarliestPossibleExpiry(&set, mockGetExpiry), 1605LL);

    mock_entry *old_entry = entries[0];
    entries[0] = mockEntryUpdate(old_entry, 1601LL);
    ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, old_entry, entries[0], 1605LL, 1601LL));

    /* The bound must cover the moved entry at 1601. */
    EXPECT_LE(vsetEarliestPossibleExpiry(&set, mockGetExpiry), 1601LL);

    for (size_t i = 0; i < total_entries; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_TRUE(vsetIsEmpty(&set));
    for (size_t i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
}

/* Same as above, but the entry is updated in place: old_entry == new_entry, and only its expiry moves
 * earlier. This is the dbIndexSet() path, which must still lower the bucket minimum. */
TEST_F(VsetTest, TestVsetHtBucketMinLowersOnInPlaceUpdate) {
    vset set;
    vsetInit(&set);

    const size_t total_entries = 200;
    mock_entry *entries[200];
    for (size_t i = 0; i < total_entries; i++) {
        char key_buf[32];
        snprintf(key_buf, sizeof(key_buf), "ht_inplace_%zu", i);
        entries[i] = mockCreateEntry(key_buf, 1605LL);
        ASSERT_TRUE(vsetAddEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_EQ(vsetEarliestPossibleExpiry(&set, mockGetExpiry), 1605LL);

    /* The entry has an expiry already, so entrySetExpiry() keeps the pointer. */
    mock_entry *moved = entrySetExpiry(entries[0], 1601LL);
    ASSERT_EQ(moved, entries[0]);
    ASSERT_TRUE(vsetUpdateEntry(&set, mockGetExpiry, moved, moved, 1605LL, 1601LL));

    /* The bound must cover the moved entry at 1601. */
    EXPECT_LE(vsetEarliestPossibleExpiry(&set, mockGetExpiry), 1601LL);

    for (size_t i = 0; i < total_entries; i++) {
        ASSERT_TRUE(vsetRemoveEntry(&set, mockGetExpiry, entries[i]));
    }
    ASSERT_TRUE(vsetIsEmpty(&set));
    for (size_t i = 0; i < total_entries; i++) {
        mockFreeEntry(entries[i]);
    }
}
