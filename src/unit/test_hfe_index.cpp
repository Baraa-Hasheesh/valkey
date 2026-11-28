/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "server.h"
}

/* Per-DB volatile-items index (db->volatile_items_by_expiry) and its helpers
 * dbIndexSet, dbIndexRemove, dbIndexMarkNotIndexed (db.c) and the hfe_index.h interface, and
 * the read-only consistency check hfeIndexCheckDb (debug.c).
 * Each test creates its own DB and frees it in TearDown. The fixture gives the
 * hashes real listpack limits, as test_t_path_hash.cpp does. */
#define HFE_IDX_TTL 60000LL
#define HFE_IDX_SLACK 5000LL

/* hashTypeDelete and objectSetKeyAndExpire copy what they keep, so the caller
 * frees the sds it passes. */
static bool hashTypeDeleteName(robj *o, const char *name) {
    sds field = sdsnew(name);
    bool deleted = hashTypeDelete(o, field);
    sdsfree(field);
    return deleted;
}

static robj *objectSetKeyNameAndExpire(robj *o, const char *name, long long expire) {
    sds key = sdsnew(name);
    o = objectSetKeyAndExpire(o, key, expire);
    sdsfree(key);
    return o;
}

/* hfeIndexIterate visit: stores the first hash it is given and stops the walk. */
static bool hfeIdxFirstVisit(robj *o, void *ctx) {
    *(robj **)ctx = o;
    return false;
}

/* Mirrors struct hfeIndex in src/hfe_index.c. hfe_index.h only forward-declares the struct, so the tests that need
 * the bucket layout read it here. It must change together with src/hfe_index.c. */
struct hfeIndex {
    vset set;
};

/* The entry count of the index of 'd', read through the interface. */
static size_t idxSize(serverDb *d) {
    size_t n = 0;
    hfeIndexStats(d->volatile_items_by_expiry, &n, NULL);
    return n;
}

/* The vset inside the index of 'd', for the tests that need its buckets. It checks the tracked size against the
 * entries first, so a layout drift fails here and not later. */
static vset *idxVset(serverDb *d) {
    vset *s = &d->volatile_items_by_expiry->set;
    EXPECT_EQ(idxSize(d), vsetSize(s));
    return s;
}

class HfeIndexTest : public ::testing::Test {
  protected:
    size_t saved_entries;
    size_t saved_value;
    serverDb *db;
    robj *objs[4];
    int nobjs;

    void SetUp() override {
        saved_entries = server.hash_max_listpack_entries;
        saved_value = server.hash_max_listpack_value;
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
        db = createDatabase(0);
        nobjs = 0;
    }

    void TearDown() override {
        /* Release the index first. It frees only its buckets, so no entry is touched, and the hashes below
         * are freed after it. The DB is freed by hand, as discardTempDb does for a temp DB, without
         * emptyDbStructure. */
        hfeIndexRelease(db->volatile_items_by_expiry);
        db->volatile_items_by_expiry = NULL;
        for (int i = 0; i < nobjs; i++) {
            kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(objs[i]));
            decrRefCount(objs[i]);
        }
        kvstoreRelease(db->keys);
        kvstoreRelease(db->expires);
        kvstoreRelease(db->keys_with_volatile_items);
        dictRelease(db->blocking_keys);
        dictRelease(db->blocking_keys_unblock_on_nokey);
        dictRelease(db->ready_keys);
        dictRelease(db->watched_keys);
        zfree(db);
        server.hash_max_listpack_entries = saved_entries;
        server.hash_max_listpack_value = saved_value;
    }

    /* Creates a hash named key with one non-volatile field "p" and one
     * volatile field "f1" at now + HFE_IDX_TTL. The hashtable form converts
     * the listpack after both fields are set. */
    robj *newHash(const char *key, bool as_hashtable) {
        robj *o = createHashObject();
        bool expired = false;
        hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        if (as_hashtable) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
        o = objectSetKeyNameAndExpire(o, key, EXPIRY_NONE);
        objs[nobjs++] = o;
        return o;
    }

    bool inKvstore(robj *o) {
        void *found = NULL;
        return kvstoreHashtableFind(db->keys_with_volatile_items, 0, objectGetKey(o), &found);
    }

    /* The check must pass. */
    void expectCheckOk(void) {
        sds err = hfeIndexCheckDb(db);
        EXPECT_TRUE(err == NULL);
        if (err) {
            ADD_FAILURE() << err;
            sdsfree(err);
        }
    }

    /* The check must fail, and its message must contain both needle strings. */
    void expectCheckFails(const char *needle) {
        sds err = hfeIndexCheckDb(db);
        if (!err) {
            ADD_FAILURE() << "check passed, expected a failure containing " << needle;
            return;
        }
        EXPECT_TRUE(strstr(err, "HFE-INDEX-CHECK") != NULL) << err;
        EXPECT_TRUE(strstr(err, needle) != NULL) << err;
        sdsfree(err);
    }
};

/* Collects the hashes that hfeIndexIterate passes to its callback. */
#define HFE_IDX_SEEN_MAX 4
typedef struct {
    robj *seen[HFE_IDX_SEEN_MAX];
    int count;
    /* The iterate visitor returns false after this many visits, 0 for never. */
    int stop_after;
} hfeIdxCollect;

static bool hfeIdxIterateVisit(robj *o, void *ctx) {
    hfeIdxCollect *c = (hfeIdxCollect *)ctx;
    if (c->count < HFE_IDX_SEEN_MAX) c->seen[c->count] = o;
    c->count++;
    return c->stop_after == 0 || c->count < c->stop_after;
}

/* How many of the first min(count, HFE_IDX_SEEN_MAX) collected hashes are o. */
static int hfeIdxCountSeen(const hfeIdxCollect *c, robj *o) {
    int n = 0;
    for (int i = 0; i < c->count && i < HFE_IDX_SEEN_MAX; i++) {
        if (c->seen[i] == o) n++;
    }
    return n;
}

/* hfeIndexStats reports the entry count and the bytes that vsetSize and vsetMemUsage report, and
 * either output may be NULL. */
TEST_F(HfeIndexTest, StatsAgreesWithVset) {
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    size_t entries = 0, bytes = 0;
    hfeIndexStats(db->volatile_items_by_expiry, &entries, &bytes);
    EXPECT_EQ(entries, 2u);
    EXPECT_EQ(entries, vsetSize(idxVset(db)));
    EXPECT_GT(bytes, 0u);
    EXPECT_EQ(bytes, vsetMemUsage(idxVset(db)));

    size_t only_entries = 0;
    hfeIndexStats(db->volatile_items_by_expiry, &only_entries, NULL);
    EXPECT_EQ(only_entries, 2u);
    size_t only_bytes = 0;
    hfeIndexStats(db->volatile_items_by_expiry, NULL, &only_bytes);
    EXPECT_EQ(only_bytes, bytes);
    hfeIndexStats(db->volatile_items_by_expiry, NULL, NULL);
    expectCheckOk();
}

/* hfeIndexIterate visits each hash once with its untagged pointer, and stops when the visitor returns
 * false. An empty index is never visited. */
TEST_F(HfeIndexTest, IterateVisitsEachHashOnceAndStopsOnFalse) {
    hfeIdxCollect none = {{NULL, NULL, NULL, NULL}, 0, 0};
    hfeIndexIterate(db->volatile_items_by_expiry, hfeIdxIterateVisit, &none);
    EXPECT_EQ(none.count, 0);

    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    robj *c = newHash("hC", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    dbIndexSet(db, c, hashTypeGetEarliestExpiry(c));

    hfeIdxCollect all = {{NULL, NULL, NULL, NULL}, 0, 0};
    hfeIndexIterate(db->volatile_items_by_expiry, hfeIdxIterateVisit, &all);
    EXPECT_EQ(all.count, 3);
    EXPECT_EQ(hfeIdxCountSeen(&all, a), 1);
    EXPECT_EQ(hfeIdxCountSeen(&all, b), 1);
    EXPECT_EQ(hfeIdxCountSeen(&all, c), 1);

    hfeIdxCollect first = {{NULL, NULL, NULL, NULL}, 0, 1};
    hfeIndexIterate(db->volatile_items_by_expiry, hfeIdxIterateVisit, &first);
    EXPECT_EQ(first.count, 1);
    expectCheckOk();
}

/* Listpack form: one entry, cache near now + HFE_IDX_TTL. */
TEST_F(HfeIndexTest, TrackListpackAddsOneEntryWithCache) {
    robj *o = newHash("h1", false);
    long long now = mstime();
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(idxSize(db), 1u);
    EXPECT_TRUE(inKvstore(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_NE(tracked, VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_GE(tracked, now + HFE_IDX_TTL - HFE_IDX_SLACK);
    EXPECT_LE(tracked, now + HFE_IDX_TTL + HFE_IDX_SLACK);
    expectCheckOk();
}

/* A second track on the same hash changes nothing. */
TEST_F(HfeIndexTest, TrackTwiceIsIdempotent) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(idxSize(db), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* The field TTL is moved earlier. The track repositions the entry
 * and the cache follows the new earliest expiry. The entry must be filed under
 * the new expiry, which dbIndexRemove proves: removal by the new cache works
 * only if the vset holds the entry at that position. */
TEST_F(HfeIndexTest, TrackAfterEarlierMoveUpdatesCache) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long now = mstime();
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), now + 30000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(idxSize(db), 1u);
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_GE(tracked, now + 30000 - HFE_IDX_SLACK);
    EXPECT_LE(tracked, now + 30000 + HFE_IDX_SLACK);
    expectCheckOk();
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    EXPECT_EQ(idxSize(db), 0u);
}

/* Ordering: after B's earlier move, B is the first entry in the
 * index (A is at now + HFE_IDX_TTL, B moved from 90000 to 30000). */
TEST_F(HfeIndexTest, TrackEarlierMoveFilesEntryFirst) {
    robj *a = newHash("hA", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    robj *b = newHash("hB", false);
    bool expired = false;
    hashTypeSet(b, sdsnew("f1"), sdsnew("v1"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    ASSERT_EQ(idxSize(db), 2u);
    hashTypeSet(b, sdsnew("f1"), sdsnew("v1"), mstime() + 30000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    EXPECT_EQ(idxSize(db), 2u);

    robj *first = NULL;
    hfeIndexIterate(db->volatile_items_by_expiry, hfeIdxFirstVisit, &first);
    ASSERT_TRUE(first != NULL);
    EXPECT_EQ(first, b);
    expectCheckOk();
}

/* The field TTL is moved later. The track changes nothing, and the
 * cache stays earlier than the new field expiry, which the check allows. */
TEST_F(HfeIndexTest, TrackAfterLaterMoveKeepsCache) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(idxSize(db), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    expectCheckOk();
}

/* Listpack: two volatile fields. The captured cache is passed to
 * the untrack made by the write that drops the last volatile field. */
TEST_F(HfeIndexTest, UntrackAfterLastVolatileFieldListpack) {
    robj *o = newHash("h1", false);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(idxSize(db), 1u);

    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f2"));
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));

    EXPECT_EQ(idxSize(db), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Hashtable: after the last volatile field is removed, the index is
 * empty and the cache reads as the sentinel. */
TEST_F(HfeIndexTest, UntrackAfterLastVolatileFieldHashtable) {
    robj *o = newHash("h1", true);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(idxSize(db), 1u);

    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f2"));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));

    EXPECT_EQ(idxSize(db), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Hashtable, the write-back case: the untrack runs while the hash
 * still has volatile fields, so the helper writes the sentinel back. The hash
 * leaves the kvstore and the index, keeps its volatile fields, and reads as the
 * sentinel. */
TEST_F(HfeIndexTest, UntrackWithVolatileFieldsLeftWritesSentinel) {
    robj *o = newHash("h1", true);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    ASSERT_NE(tracked, VOLATILE_TRACKED_NOT_INDEXED);

    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    EXPECT_EQ(idxSize(db), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_TRUE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* dbIndexRemove with a tracked value that is not in the index
 * returns false and does not assert, and the index keeps its entries. The
 * expiry only selects the bucket: within a bucket vset matches the entry by
 * pointer (removeFromBucket_SINGLE and _VECTOR in vset.c). So a wrong expiry
 * is only detected for a hash that is not in the index at all, which is the
 * case tested here. Hash A is indexed. Hash B is not, and it is untracked
 * with A's value. */
TEST_F(HfeIndexTest, UntrackAtNonIndexedHashReturnsFalse) {
    robj *a = newHash("hA", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    long long tracked_a = hashTypeGetTrackedExpiry(a);
    robj *b = newHash("hB", false);
    ASSERT_EQ(idxSize(db), 1u);
    EXPECT_FALSE(dbIndexRemove(db, b, tracked_a));
    EXPECT_EQ(idxSize(db), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(a), tracked_a);
}

/* The other case: a hash that was never indexed. The untrack with
 * a non-sentinel value returns false, and the index stays empty. */
TEST_F(HfeIndexTest, UntrackAtUnindexedHashReturnsFalse) {
    robj *o = newHash("h1", false);
    EXPECT_FALSE(dbIndexRemove(db, o, 12345));
    EXPECT_EQ(idxSize(db), 0u);
}

/* A hashtable hash that lost its volatile fields (cache is the
 * sentinel) goes back into the index when it gets a volatile field again. */
TEST_F(HfeIndexTest, TrackAgainAfterLosingVolatileFields) {
    robj *o = newHash("h1", true);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    ASSERT_EQ(idxSize(db), 0u);

    bool expired = false;
    hashTypeSet(o, sdsnew("f3"), sdsnew("v3"), mstime() + HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(idxSize(db), 1u);
    EXPECT_NE(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Sentinel side: dbIndexMarkNotIndexed puts a volatile
 * hash in the kvstore and writes the sentinel, and it is not in the index. */
TEST_F(HfeIndexTest, TrackAtSentinelLeavesHashOutOfIndex) {
    robj *o = newHash("h1", false);
    dbIndexMarkNotIndexed(db, o);
    EXPECT_EQ(idxSize(db), 0u);
    EXPECT_TRUE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
}

/* Sentinel side, positive: a hash with no volatile fields that is in
 * the kvstore with the sentinel cache passes the check. The field is deleted
 * first, because dbIndexSet asserts the hash is volatile. */
TEST_F(HfeIndexTest, CheckAcceptsNonVolatileHashWithSentinel) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    kvstoreHashtableAdd(db->keys_with_volatile_items, 0, o);
    EXPECT_EQ(idxSize(db), 0u);
    expectCheckOk();
}

/* A volatile hash in the kvstore but not in the index is
 * reported with its key name. */
TEST_F(HfeIndexTest, CheckReportsVolatileHashMissingFromIndex) {
    robj *o = newHash("h1", false);
    hashTypeSetTrackedExpiry(o, VOLATILE_TRACKED_NOT_INDEXED);
    kvstoreHashtableAdd(db->keys_with_volatile_items, 0, o);
    long long before = hashTypeGetTrackedExpiry(o);
    size_t size_before = idxSize(db);
    expectCheckFails("h1");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(idxSize(db), size_before);
}

/* An index entry whose hash is gone from the kvstore is reported.
 * The check does not dereference the entry, so the message names the pointer,
 * not a key. The check leaves the index and the cache unchanged. */
TEST_F(HfeIndexTest, CheckReportsIndexEntryWithoutKvstoreHash) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    size_t size_before = idxSize(db);
    kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(o));
    expectCheckFails("index entry");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(idxSize(db), size_before);
}

/* A cache later than the earliest field expiry is reported
 * (the check is strict in this task). The check leaves the cache unchanged. */
TEST_F(HfeIndexTest, CheckReportsCacheLaterThanBound) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    ASSERT_TRUE(dbIndexRemove(db, o, tracked));
    long long later = mstime() + HFE_IDX_TTL + 100000;
    dbIndexSet(db, o, later);
    size_t size_before = idxSize(db);
    expectCheckFails("h1");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), later);
    EXPECT_EQ(idxSize(db), size_before);
}

/* A tracked size that does not match the entries is reported with the base text, exactly.
 * The size is skewed by hand, so this passes on base too. It guards a fix that counts the entries instead of reading
 * the tracked size, or one that changes the message. The skew is undone before any assertion, so a failure cannot
 * leave the index inconsistent at TearDown. vsetSize's own assert is off for the skewed size. */
TEST_F(HfeIndexTest, CheckReportsSizeMismatchWithBaseText) {
    server.enable_debug_assert = 0;
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    expectCheckOk();
    vset *s = idxVset(db);
    s->size++;
    sds err = hfeIndexCheckDb(db);
    s->size--;
    ASSERT_TRUE(err != NULL);
    EXPECT_STREQ(err, "HFE-INDEX-CHECK: index size does not match its entries");
    sdsfree(err);
    expectCheckOk();
}
