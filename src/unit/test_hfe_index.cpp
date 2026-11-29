/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "server.h"
}

/* dbSwapDatabases is not declared in server.h. */
extern "C" int dbSwapDatabases(int id1, int id2);

/* Per-DB volatile-items index (db->volatile_items_by_expiry) and its helpers
 * dbIndexSet, dbIndexRemove, dbIndexMarkNotIndexed (db.c) and the hfe_index.h interface, and
 * the read-only consistency check hfeIndexCheckDb (debug.c).
 * Each test creates its own DB and frees it in TearDown. The fixture gives the
 * hashes real listpack limits, as test_t_path_hash.cpp does. */
#define HFE_IDX_TTL 60000LL
#define HFE_IDX_SLACK 5000LL
#define HFE_IDX_SWEEP_N 10000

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

class HfeIndexTest : public ::testing::Test {
  protected:
    size_t saved_entries;
    size_t saved_value;
    serverDb *db;
    robj *objs[4];
    int nobjs;
    int saved_debug_assert;
    mstime_t saved_server_mstime;

    void SetUp() override {
        saved_entries = server.hash_max_listpack_entries;
        saved_value = server.hash_max_listpack_value;
        saved_debug_assert = server.enable_debug_assert;
        saved_server_mstime = server.mstime;
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
        db = createDatabase(0);
        nobjs = 0;
    }

    void TearDown() override {
        /* Empty the index first, so no entry refers to a freed hash. */
        hfeIndexClear(&db->volatile_items_by_expiry);
        for (int i = 0; i < nobjs; i++) {
            kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(objs[i]));
            decrRefCount(objs[i]);
        }
        /* Release the index here. The DB is freed by hand, as discardTempDb
         * does for a temp DB, without emptyDbStructure. */
        vsetRelease(&db->volatile_items_by_expiry);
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
        server.enable_debug_assert = saved_debug_assert;
        server.mstime = saved_server_mstime;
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

    /* Creates a hash named key with the non-volatile field "p" and, when t is not 0, the volatile fields
     * "f1" at t + 100000 and "f2" at t + 200000. The hashtable form converts the listpack after the fields
     * are set. The hash is not indexed. */
    robj *newAnchoredHash(const char *key, long long t, bool as_hashtable) {
        robj *o = createHashObject();
        bool expired = false;
        hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), t + 100000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), t + 200000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        if (as_hashtable) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
        o = objectSetKeyNameAndExpire(o, key, EXPIRY_NONE);
        objs[nobjs++] = o;
        return o;
    }

    /* Hands a fixture hash to the keyspace: it leaves objs[], so TearDown
     * neither deletes nor decrRefs it, and kvstoreRelease frees it once. */
    void giveToKeyspace(robj *o) {
        for (int i = 0; i < nobjs; i++) {
            if (objs[i] == o) {
                objs[i] = objs[nobjs - 1];
                nobjs--;
                break;
            }
        }
        kvstoreHashtableAdd(db->keys, 0, o);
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

    /* Scenario 4 (requeue, importing form): a due field of a hash in an importing
     * slot is not reclaimed by the FIELDS loop. The hash is re-queued at
     * now + ACTIVE_EXPIRE_REQUEUE_MS, before any cache write. The later reclaim
     * after the import is covered by the cluster test. */
    void runImportingRequeue(bool as_hashtable) {
        /* activeExpireFieldsDb reads the clock through getMonotonicUs, set by monotonicInit. */
        monotonicInit();
        robj *o = newHash("h1", as_hashtable);
        int didx = getKVStoreIndexForKey(objectGetKey(o));
        /* The importing flag is set only on an empty slot, so set it before the hash joins the DB. */
        kvstoreSetIsImporting(db->keys_with_volatile_items, didx, 1);
        giveToKeyspace(o);
        dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
        mstime_t saved = server.mstime;

        /* newHash sets f1 at mstime() + HFE_IDX_TTL, so f1 is due at that time. */
        mstime_t due_now = mstime() + HFE_IDX_TTL + 1000;
        server.mstime = due_now;

        long visited = 0, reclaimed = 0;
        activeExpireFieldsDb(db, getMonotonicUs(), 1000000000LL, &visited, &reclaimed);
        EXPECT_EQ(visited, 1);
        EXPECT_EQ(reclaimed, 0);
        EXPECT_EQ(hashTypeLength(o), 2u);
        EXPECT_EQ(hashTypeGetTrackedExpiry(o), due_now + ACTIVE_EXPIRE_REQUEUE_MS);
        expectCheckOk();

        /* Restore the state the import left: clear the flag and the test clock. */
        kvstoreSetIsImporting(db->keys_with_volatile_items, didx, 0);
        server.mstime = saved;
    }
};

/* Scenario 11: a new DB has an empty index, and the fixture frees it. */
TEST_F(HfeIndexTest, NewDbIndexIsEmpty) {
    EXPECT_TRUE(vsetIsEmpty(&db->volatile_items_by_expiry));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
}

/* Collects the hashes that hfeIndexIterate and hfeIndexPopDue pass to their callbacks. */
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

static int hfeIdxPopVisit(robj *o, void *ctx) {
    hfeIdxCollect *c = (hfeIdxCollect *)ctx;
    if (c->count < HFE_IDX_SEEN_MAX) c->seen[c->count] = o;
    c->count++;
    return 1;
}

/* How many of the first min(count, HFE_IDX_SEEN_MAX) collected hashes are o. */
static int hfeIdxCountSeen(const hfeIdxCollect *c, robj *o) {
    int n = 0;
    for (int i = 0; i < c->count && i < HFE_IDX_SEEN_MAX; i++) {
        if (c->seen[i] == o) n++;
    }
    return n;
}

/* Scenario 12: hfeIndexStats reports the entry count and the bytes that vsetSize and vsetMemUsage report, and
 * either output may be NULL. */
TEST_F(HfeIndexTest, StatsAgreesWithVset) {
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    size_t entries = 0, bytes = 0;
    hfeIndexStats(&db->volatile_items_by_expiry, &entries, &bytes);
    EXPECT_EQ(entries, 2u);
    EXPECT_EQ(entries, vsetSize(&db->volatile_items_by_expiry));
    EXPECT_GT(bytes, 0u);
    EXPECT_EQ(bytes, vsetMemUsage(&db->volatile_items_by_expiry));

    size_t only_entries = 0;
    hfeIndexStats(&db->volatile_items_by_expiry, &only_entries, NULL);
    EXPECT_EQ(only_entries, 2u);
    size_t only_bytes = 0;
    hfeIndexStats(&db->volatile_items_by_expiry, NULL, &only_bytes);
    EXPECT_EQ(only_bytes, bytes);
    hfeIndexStats(&db->volatile_items_by_expiry, NULL, NULL);
    expectCheckOk();
}

/* Scenario 12: hfeIndexIterate visits each hash once with its untagged pointer, and stops when the visitor returns
 * false. An empty index is never visited. */
TEST_F(HfeIndexTest, IterateVisitsEachHashOnceAndStopsOnFalse) {
    hfeIdxCollect none = {{NULL, NULL, NULL, NULL}, 0, 0};
    hfeIndexIterate(&db->volatile_items_by_expiry, hfeIdxIterateVisit, &none);
    EXPECT_EQ(none.count, 0);

    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    robj *c = newHash("hC", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    dbIndexSet(db, c, hashTypeGetEarliestExpiry(c));

    hfeIdxCollect all = {{NULL, NULL, NULL, NULL}, 0, 0};
    hfeIndexIterate(&db->volatile_items_by_expiry, hfeIdxIterateVisit, &all);
    EXPECT_EQ(all.count, 3);
    EXPECT_EQ(hfeIdxCountSeen(&all, a), 1);
    EXPECT_EQ(hfeIdxCountSeen(&all, b), 1);
    EXPECT_EQ(hfeIdxCountSeen(&all, c), 1);

    hfeIdxCollect first = {{NULL, NULL, NULL, NULL}, 0, 1};
    hfeIndexIterate(&db->volatile_items_by_expiry, hfeIdxIterateVisit, &first);
    EXPECT_EQ(first.count, 1);
    expectCheckOk();
}

/* Scenario 12: hfeIndexEarliestPossible is not later than the cache of any hash in a non-empty index. */
TEST_F(HfeIndexTest, EarliestPossibleIsNotLaterThanAnyCache) {
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    bool expired = false;
    hashTypeSet(b, sdsnew("f1"), sdsnew("v1"), mstime() + 30000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 2u);
    long long earliest = hfeIndexEarliestPossible(&db->volatile_items_by_expiry);
    EXPECT_LE(earliest, hashTypeGetTrackedExpiry(a));
    EXPECT_LE(earliest, hashTypeGetTrackedExpiry(b));
    expectCheckOk();
}

/* Scenario 12: hfeIndexPopDue on an empty index returns 0 and calls nothing. */
TEST_F(HfeIndexTest, PopDueOnEmptyIndexReturnsZero) {
    hfeIdxCollect c = {{NULL, NULL, NULL, NULL}, 0, 0};
    size_t n = hfeIndexPopDue(&db->volatile_items_by_expiry, hfeIdxPopVisit, mstime() + HFE_IDX_TTL * 10, 10, &c);
    EXPECT_EQ(n, 0u);
    EXPECT_EQ(c.count, 0);
}

/* Scenario 12: hfeIndexPopDue with a front bound later than now returns 0, calls nothing, and removes nothing.
 * Two hashes are due at T + HFE_IDX_TTL and one at T + 10 * HFE_IDX_TTL. */
TEST_F(HfeIndexTest, PopDueNotYetDueReturnsZero) {
    long long T = mstime();
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    robj *c = newHash("hC", false);
    bool expired = false;
    hashTypeSet(c, sdsnew("f1"), sdsnew("v1"), T + 10 * HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    dbIndexSet(db, c, hashTypeGetEarliestExpiry(c));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 3u);

    hfeIdxCollect got = {{NULL, NULL, NULL, NULL}, 0, 0};
    size_t n = hfeIndexPopDue(&db->volatile_items_by_expiry, hfeIdxPopVisit, T, 10, &got);
    EXPECT_EQ(n, 0u);
    EXPECT_EQ(got.count, 0);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 3u);
    expectCheckOk();
}

/* Scenario 12: hfeIndexPopDue pops the due hashes, passes their untagged pointers to the callback, and leaves the
 * later hash in the index. A popped hash is then re-queued the way the expire pass does it (mark not indexed, then
 * set at now + ACTIVE_EXPIRE_REQUEUE_MS). */
TEST_F(HfeIndexTest, PopDueRemovesDueHashesAndKeepsLaterOne) {
    long long T = mstime();
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    robj *c = newHash("hC", false);
    bool expired = false;
    hashTypeSet(c, sdsnew("f1"), sdsnew("v1"), T + 10 * HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    dbIndexSet(db, c, hashTypeGetEarliestExpiry(c));
    long long c_cache = hashTypeGetTrackedExpiry(c);
    long long due = T + HFE_IDX_TTL + 1000;

    hfeIdxCollect got = {{NULL, NULL, NULL, NULL}, 0, 0};
    size_t n = hfeIndexPopDue(&db->volatile_items_by_expiry, hfeIdxPopVisit, due, 10, &got);
    EXPECT_EQ(n, 2u);
    EXPECT_EQ(got.count, 2);
    EXPECT_EQ(hfeIdxCountSeen(&got, a), 1);
    EXPECT_EQ(hfeIdxCountSeen(&got, b), 1);
    EXPECT_EQ(hfeIdxCountSeen(&got, c), 0);

    size_t entries = 0;
    hfeIndexStats(&db->volatile_items_by_expiry, &entries, NULL);
    EXPECT_EQ(entries, 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(c), c_cache);
    EXPECT_LE(hfeIndexEarliestPossible(&db->volatile_items_by_expiry), c_cache);

    /* Re-queue the popped hashes as the expire pass does, so the check sees them indexed again. The requeue
     * clause is relative to the server clock, so the clock is the pop time while the hashes are re-queued. */
    mstime_t saved = server.mstime;
    server.mstime = due;
    for (int i = 0; i < 2; i++) {
        dbIndexMarkNotIndexed(db, got.seen[i]);
        dbIndexSet(db, got.seen[i], due + ACTIVE_EXPIRE_REQUEUE_MS);
    }
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 3u);
    expectCheckOk();
    server.mstime = saved;
}

/* Scenario 12: hfeIndexPopDue pops at most max_count hashes. */
TEST_F(HfeIndexTest, PopDueHonorsMaxCount) {
    long long T = mstime();
    robj *a = newHash("hA", false);
    robj *b = newHash("hB", true);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    long long due = T + HFE_IDX_TTL + 1000;

    hfeIdxCollect got = {{NULL, NULL, NULL, NULL}, 0, 0};
    size_t n = hfeIndexPopDue(&db->volatile_items_by_expiry, hfeIdxPopVisit, due, 1, &got);
    EXPECT_EQ(n, 1u);
    EXPECT_EQ(got.count, 1);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    mstime_t saved = server.mstime;
    server.mstime = due;
    dbIndexMarkNotIndexed(db, got.seen[0]);
    dbIndexSet(db, got.seen[0], due + ACTIVE_EXPIRE_REQUEUE_MS);
    expectCheckOk();
    server.mstime = saved;
}

/* Scenario 1, listpack form: one entry, cache near now + HFE_IDX_TTL. */
TEST_F(HfeIndexTest, TrackListpackAddsOneEntryWithCache) {
    robj *o = newHash("h1", false);
    long long now = mstime();
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_TRUE(inKvstore(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_NE(tracked, VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_GE(tracked, now + HFE_IDX_TTL - HFE_IDX_SLACK);
    EXPECT_LE(tracked, now + HFE_IDX_TTL + HFE_IDX_SLACK);
    expectCheckOk();
}

/* Scenario 1, hashtable form: one entry, cache set and not the sentinel. */
TEST_F(HfeIndexTest, TrackHashtableAddsOneEntryWithCache) {
    robj *o = newHash("h1", true);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_TRUE(inKvstore(o));
    EXPECT_NE(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Scenario 2: a second track on the same hash changes nothing. */
TEST_F(HfeIndexTest, TrackTwiceIsIdempotent) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Scenario 3: the field TTL is moved earlier. The track repositions the entry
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
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_GE(tracked, now + 30000 - HFE_IDX_SLACK);
    EXPECT_LE(tracked, now + 30000 + HFE_IDX_SLACK);
    expectCheckOk();
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
}

/* Scenario 3, ordering: after B's earlier move, B is the first entry in the
 * index (A is at now + HFE_IDX_TTL, B moved from 90000 to 30000). */
TEST_F(HfeIndexTest, TrackEarlierMoveFilesEntryFirst) {
    robj *a = newHash("hA", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    robj *b = newHash("hB", false);
    bool expired = false;
    hashTypeSet(b, sdsnew("f1"), sdsnew("v1"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 2u);
    hashTypeSet(b, sdsnew("f1"), sdsnew("v1"), mstime() + 30000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 2u);

    robj *first = NULL;
    hfeIndexIterate(&db->volatile_items_by_expiry, hfeIdxFirstVisit, &first);
    ASSERT_TRUE(first != NULL);
    EXPECT_EQ(first, b);
    expectCheckOk();
}

/* Scenario 4: the field TTL is moved later. The track changes nothing, and the
 * cache stays earlier than the new field expiry, which the check allows. */
TEST_F(HfeIndexTest, TrackAfterLaterMoveKeepsCache) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    expectCheckOk();
}

/* Scenario 5, listpack: two volatile fields. The captured cache is passed to
 * the untrack made by the write that drops the last volatile field. */
TEST_F(HfeIndexTest, UntrackAfterLastVolatileFieldListpack) {
    robj *o = newHash("h1", false);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f2"));
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));

    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Scenario 5, hashtable: after the last volatile field is removed, the index is
 * empty and the cache reads as the sentinel. */
TEST_F(HfeIndexTest, UntrackAfterLastVolatileFieldHashtable) {
    robj *o = newHash("h1", true);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + 90000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f2"));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));

    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Scenario 5, hashtable, the write-back case: the untrack runs while the hash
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
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_FALSE(inKvstore(o));
    EXPECT_TRUE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    expectCheckOk();
}

/* Scenario 6: dbIndexRemove with a tracked value that is not in the index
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
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_FALSE(dbIndexRemove(db, b, tracked_a));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(a), tracked_a);
}

/* Scenario 6, the other case: a hash that was never indexed. The untrack with
 * a non-sentinel value returns false, and the index stays empty. */
TEST_F(HfeIndexTest, UntrackAtUnindexedHashReturnsFalse) {
    robj *o = newHash("h1", false);
    EXPECT_FALSE(dbIndexRemove(db, o, 12345));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
}

/* dbIndexRemove (no explicit cache): removes the hash from the kvstore and the
 * index using its own cache. */
TEST_F(HfeIndexTest, UntrackUsesOwnCache) {
    robj *o = newHash("h1", true);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_FALSE(inKvstore(o));
    expectCheckOk();
}

/* Scenario 7: a hashtable hash that lost its volatile fields (cache is the
 * sentinel) goes back into the index when it gets a volatile field again. */
TEST_F(HfeIndexTest, TrackAgainAfterLosingVolatileFields) {
    robj *o = newHash("h1", true);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    EXPECT_TRUE(hashTypeDeleteName(o, "f1"));
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);

    bool expired = false;
    hashTypeSet(o, sdsnew("f3"), sdsnew("v3"), mstime() + HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_NE(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Scenario 8, sentinel side: dbIndexMarkNotIndexed puts a volatile
 * hash in the kvstore and writes the sentinel, and it is not in the index. */
TEST_F(HfeIndexTest, TrackAtSentinelLeavesHashOutOfIndex) {
    robj *o = newHash("h1", false);
    dbIndexMarkNotIndexed(db, o);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_TRUE(inKvstore(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
}

/* Scenario 8, sentinel side, negative: a volatile hash left at the sentinel is
 * not in the index, so the check reports it by key name. */
TEST_F(HfeIndexTest, CheckReportsVolatileHashAtSentinel) {
    robj *o = newHash("h1", false);
    dbIndexMarkNotIndexed(db, o);
    expectCheckFails("h1");
}

/* Scenario 8, sentinel side, positive: a hash with no volatile fields that is in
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
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    expectCheckOk();
}

/* Scenario 8, expiry side: dbIndexSet with a real expiry adds one entry
 * whose cache is that expiry. The expiry is the field's own expiry, so the cache
 * is not later than the bound. */
TEST_F(HfeIndexTest, TrackAtExpiryAddsEntryWithGivenCache) {
    robj *o = newHash("h1", false);
    long long expiry = hashTypeGetEarliestExpiry(o);
    dbIndexSet(db, o, expiry);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), expiry);
    expectCheckOk();
}

/* Scenario 9(a): a volatile hash in the kvstore but not in the index is
 * reported with its key name. */
TEST_F(HfeIndexTest, CheckReportsVolatileHashMissingFromIndex) {
    robj *o = newHash("h1", false);
    hashTypeSetTrackedExpiry(o, VOLATILE_TRACKED_NOT_INDEXED);
    kvstoreHashtableAdd(db->keys_with_volatile_items, 0, o);
    long long before = hashTypeGetTrackedExpiry(o);
    size_t size_before = vsetSize(&db->volatile_items_by_expiry);
    expectCheckFails("h1");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), size_before);
}

/* Scenario 9(b): an index entry whose hash is gone from the kvstore is reported.
 * The check does not dereference the entry, so the message names the pointer,
 * not a key. The check leaves the index and the cache unchanged. */
TEST_F(HfeIndexTest, CheckReportsIndexEntryWithoutKvstoreHash) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long before = hashTypeGetTrackedExpiry(o);
    size_t size_before = vsetSize(&db->volatile_items_by_expiry);
    kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(o));
    expectCheckFails("index entry");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), size_before);
}

/* Scenario 9(c): a cache later than the earliest field expiry is reported
 * (the check is strict in this task). The check leaves the cache unchanged. */
TEST_F(HfeIndexTest, CheckReportsCacheLaterThanBound) {
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    ASSERT_TRUE(dbIndexRemove(db, o, tracked));
    long long later = mstime() + HFE_IDX_TTL + 100000;
    dbIndexSet(db, o, later);
    size_t size_before = vsetSize(&db->volatile_items_by_expiry);
    expectCheckFails("h1");
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), later);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), size_before);
}

/* Scenario 4 (check text): a tracked size that does not match the entries is reported with the base text, exactly.
 * The size is skewed by hand, so this passes on base too. It guards a fix that counts the entries instead of reading
 * the tracked size, or one that changes the message. The skew is undone before any assertion, so a failure cannot
 * leave the index inconsistent at TearDown. vsetSize's own assert is off for the skewed size. */
TEST_F(HfeIndexTest, CheckReportsSizeMismatchWithBaseText) {
    server.enable_debug_assert = 0;
    robj *o = newHash("h1", false);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    expectCheckOk();
    db->volatile_items_by_expiry.size++;
    sds err = hfeIndexCheckDb(db);
    db->volatile_items_by_expiry.size--;
    ASSERT_TRUE(err != NULL);
    EXPECT_STREQ(err, "HFE-INDEX-CHECK: index size does not match its entries");
    sdsfree(err);
    expectCheckOk();
}

/* Scenario 10: memory of index entries at 24h, 30d and 1y spreads. Prints the
 * numbers for the PR (N2). Asserts only that the usage is positive. */
TEST_F(HfeIndexTest, MemorySweepOfIndexEntries) {
    static const long long spans[3] = {24LL * 3600 * 1000, 30LL * 24 * 3600 * 1000, 365LL * 24 * 3600 * 1000};
    static const char *names[3] = {"24h", "30d", "1y"};
    for (int s = 0; s < 3; s++) {
        long long now = mstime();
        robj **hs = (robj **)zcalloc(sizeof(robj *) * HFE_IDX_SWEEP_N);
        long long *exps = (long long *)zcalloc(sizeof(long long) * HFE_IDX_SWEEP_N);
        for (int i = 0; i < HFE_IDX_SWEEP_N; i++) {
            char name[32];
            snprintf(name, sizeof(name), "sw%d-%d", s, i);
            exps[i] = now + (spans[s] / HFE_IDX_SWEEP_N) * (i + 1);
            robj *o = createHashObject();
            bool expired = false;
            hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), exps[i], HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
            o = objectSetKeyNameAndExpire(o, name, EXPIRY_NONE);
            hs[i] = o;
            dbIndexSet(db, o, exps[i]);
        }
        size_t mem;
        hfeIndexStats(&db->volatile_items_by_expiry, NULL, &mem);
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), (size_t)HFE_IDX_SWEEP_N);
        EXPECT_GT(mem, (size_t)0);
        printf("HFE index memory: span=%s entries=%d vset_bytes=%zu bytes_per_entry=%.2f\n", names[s], HFE_IDX_SWEEP_N,
               mem, (double)mem / HFE_IDX_SWEEP_N);
        for (int i = 0; i < HFE_IDX_SWEEP_N; i++) {
            EXPECT_TRUE(dbIndexRemove(db, hs[i], exps[i]));
            decrRefCount(hs[i]);
        }
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
        zfree(hs);
        zfree(exps);
    }
}

/* Adds a hash with one volatile field to the keyspace of 'd' under 'key', and
 * files it in the index, as the write path does. The keyspace owns the hash.
 * dbAdd is not used: it sends a keyspace notification, which needs module state
 * the unit binary does not set up. */
static robj *addIndexedHash(serverDb *d, const char *key) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + HFE_IDX_TTL, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE,
                &expired);
    o = objectSetKeyNameAndExpire(o, key, EXPIRY_NONE);
    kvstoreHashtableAdd(d->keys, 0, o);
    dbTrackKeyWithVolatileItems(d, o);
    dbIndexSet(d, o, hashTypeGetEarliestExpiry(o));
    return o;
}

/* Scenario 1 (SWAPDB): the index entries follow the hashes. dbSwapDatabases is
 * the production path. After the swap the hash is in server.db[1], so the index
 * entry must be in server.db[1] too, and server.db[0] must have none. The swap
 * is undone before the end, so the fixture frees its own DB. */
TEST_F(HfeIndexTest, SwapDbMovesIndexWithHashes) {
    serverDb *other = createDatabase(1);
    int saved_dbnum = server.dbnum;
    serverDb **saved_db = server.db;
    serverDb *arr[2] = {db, other};
    server.dbnum = 2;
    server.db = arr;

    addIndexedHash(db, "h1");
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    EXPECT_EQ(dbSwapDatabases(0, 1), C_OK);
    EXPECT_EQ(vsetSize(&other->volatile_items_by_expiry), 1u);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    if (vsetSize(&other->volatile_items_by_expiry) == 1) {
        sds err = hfeIndexCheckDb(other);
        EXPECT_TRUE(err == NULL) << (err ? err : sdsempty());
        if (err) sdsfree(err);
    }

    EXPECT_EQ(dbSwapDatabases(0, 1), C_OK);
    server.dbnum = saved_dbnum;
    server.db = saved_db;

    /* The hash is back in db, so the fixture's TearDown frees it with the keyspace. */
    hfeIndexClear(&other->volatile_items_by_expiry);
    vsetRelease(&other->volatile_items_by_expiry);
    kvstoreRelease(other->keys);
    kvstoreRelease(other->expires);
    kvstoreRelease(other->keys_with_volatile_items);
    dictRelease(other->blocking_keys);
    dictRelease(other->blocking_keys_unblock_on_nokey);
    dictRelease(other->ready_keys);
    dictRelease(other->watched_keys);
    zfree(other);
}

/* Whole-DB and pointer-move paths (t5). The keyspace owns the hashes it holds
 * (giveToKeyspace), so kvstoreRelease frees them once, and TearDown does not. */

/* t5 scenario 2: sync empty (emptyDbStructure, as FLUSHDB and FLUSHALL do)
 * must clear the index at the same point it empties the kvstore. */
TEST_F(HfeIndexTest, SyncEmptyClearsIndex) {
    robj *a = newHash("h1", true);
    robj *b = newHash("h2", false);
    giveToKeyspace(a);
    giveToKeyspace(b);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 2u);

    serverDb *arr[1] = {db};
    emptyDbStructure(arr, 0, 0, NULL);
    EXPECT_EQ(kvstoreSize(db->keys), 0u);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    /* Only read the index once it is known to be empty: on a broken tree its
     * entries point to hashes the keyspace has already freed. */
    if (vsetSize(&db->volatile_items_by_expiry) == 0) {
        expectCheckOk();
        /* The DB stays in use: the cleared index accepts a new track. */
        robj *c = newHash("h3", false);
        giveToKeyspace(c);
        dbIndexSet(db, c, hashTypeGetEarliestExpiry(c));
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
        expectCheckOk();
    }
}

/* t5 scenario 7 (refcount-1 swap path of dbSetValue, reached through
 * dbReplaceValue): a keyspace hash with volatile fields is in the index. The
 * value is replaced by a non-volatile hash. The old entry must leave the index,
 * because after the swap the keyspace robj carries the new payload and cache. */
TEST_F(HfeIndexTest, ReplaceValueSwapPathUntracksOldRobj) {
    robj *o = newHash("h1", true);
    giveToKeyspace(o);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    bool expired = false;
    robj *val = createHashObject();
    hashTypeSet(val, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    robj *key = createStringObject("h1", 2);
    robj *valref = val;
    dbReplaceValue(db, key, &valref);
    decrRefCount(key);

    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    if (vsetSize(&db->volatile_items_by_expiry) == 0) expectCheckOk();
}

/* t5 scenario 3, async flush: emptyDbAsync cannot run in the unit binary (it
 * needs the bio threads), so this performs the same detach and install by hand,
 * then calls lazyfreeFreeDatabase directly. The index goes to the lazyfree job
 * as a heap copy, and the job frees only its buckets. The entry is a keyspace
 * robj, freed once by kvstoreRelease of the old keyspace. */
TEST_F(HfeIndexTest, AsyncFlushDetachesIndexAndFreesBuckets) {
    robj *a = newHash("h1", true);
    robj *b = newHash("h2", false);
    giveToKeyspace(a);
    giveToKeyspace(b);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    dbIndexSet(db, b, hashTypeGetEarliestExpiry(b));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 2u);

    kvstore *oldkeys = db->keys, *oldexpires = db->expires, *oldkvv = db->keys_with_volatile_items;
    db->keys = kvstoreCreate(&kvstoreKeysHashtableType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);
    db->expires = kvstoreCreate(&kvstoreExpiresHashtableType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);
    db->keys_with_volatile_items = kvstoreCreate(&kvstoreExpiresHashtableType, 0, KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND);
    vset *oldindex = (vset *)zmalloc(sizeof(vset));
    *oldindex = db->volatile_items_by_expiry;
    hfeIndexInit(&db->volatile_items_by_expiry);

    /* The live index is the new empty one at once, and the job has the old. */
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    EXPECT_EQ(vsetSize(oldindex), 2u);
    expectCheckOk();

    void *args[4] = {oldkeys, oldexpires, oldkvv, oldindex};
    lazyfreeFreeDatabase(args);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    expectCheckOk();
}

/* t5 scenario 5/6, realloc helper: old == new with a tracked entry is a no-op
 * on the index, and the entry stays findable under its cache. */
TEST_F(HfeIndexTest, ReplaceReallocatedSameObjectKeepsEntry) {
    robj *o = newHash("h1", true);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    dbIndexReplaceReallocated(db, o, o, tracked);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), tracked);
    EXPECT_TRUE(dbIndexRemove(db, o, tracked));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
}

/* t5 scenario 6, realloc with a sentinel robj: a hash that is not in the index
 * is moved with the sentinel cache. The index is unchanged, and its size is the
 * same. The tracked entry of hash A is not touched. */
TEST_F(HfeIndexTest, ReplaceReallocatedSentinelLeavesIndexUnchanged) {
    robj *a = newHash("hA", false);
    dbIndexSet(db, a, hashTypeGetEarliestExpiry(a));
    robj *b = newHash("hB", false);
    long long tracked_a = hashTypeGetTrackedExpiry(a);
    dbIndexReplaceReallocated(db, b, b, VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(a), tracked_a);
    EXPECT_TRUE(dbIndexRemove(db, a, tracked_a));
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
}

/* t5 scenario 5, moved pointer through the production caller: setExpire adds
 * an expire to an indexed hash with volatile fields. objectSetExpire reallocates
 * the robj (the expire field grows it), so the index entry must move to the new
 * pointer under the same cache. Valgrind proves the old pointer is not read. */
TEST_F(HfeIndexTest, SetExpireReallocMovesIndexedHash) {
    robj *o = newHash("h1", true);
    giveToKeyspace(o);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    long long tracked = hashTypeGetTrackedExpiry(o);
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    robj *key = createStringObject("h1", 2);
    robj *n = setExpire(NULL, db, key, mstime() + 100000);
    decrRefCount(key);
    /* The robj grows with the expire field, so the pointer must move. */
    EXPECT_NE(n, o);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    if (vsetSize(&db->volatile_items_by_expiry) == 1) {
        expectCheckOk();
        EXPECT_EQ(hashTypeGetTrackedExpiry(n), tracked);
        EXPECT_TRUE(dbIndexRemove(db, n, tracked));
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    }
}

/* t5 scenario 7, shared path of dbSetValue: the OLD value is shared (refcount
 * 2), and the new value is a fresh non-volatile hash with refcount 1. The
 * else branch then reuses the new value's ptr (object.c objectSetKeyAndExpire),
 * so nothing panics. The old entry must leave the index before the replace. */
TEST_F(HfeIndexTest, ReplaceValueSharedOldPathUntracksOldRobj) {
    robj *o = newHash("h1", true);
    giveToKeyspace(o);
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    incrRefCount(o); /* a second holder: old->refcount == 2 */
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

    bool expired = false;
    robj *val = createHashObject();
    hashTypeSet(val, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    robj *key = createStringObject("h1", 2);
    robj *valref = val;
    dbReplaceValue(db, key, &valref);
    decrRefCount(key);

    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    if (vsetSize(&db->volatile_items_by_expiry) == 0) expectCheckOk();

    /* The keyspace now holds a pointer that is not o. */
    void *found = NULL;
    sds lookup = sdsnew("h1");
    ASSERT_TRUE(kvstoreHashtableFind(db->keys, 0, lookup, &found));
    sdsfree(lookup);
    EXPECT_NE(found, (void *)o);

    /* Drop the extra reference. The keyspace no longer holds o. */
    decrRefCount(o);
}

/* Scenario 11, RAX shrink: a hashtable hash with 150 volatile fields has a RAX
 * field vset of two buckets more than one window apart, so the index files it
 * under the exact minimum of the near fields. The near fields are added after
 * the far ones, in descending expiry order, so the near bucket vector is not
 * sorted. Removing the far fields shrinks the RAX to that vector, and the vset
 * must sort it, or its first entry (not the minimum) becomes the estimate. The
 * track after the removal must keep the entry at the minimum. The expiries are
 * not aligned to the bucket end. */
TEST_F(HfeIndexTest, TrackRaxShrinkKeepsExactMinimum) {
    /* Anchor the expiries to a multiple of 8192 ms (VOLATILESET_BUCKET_INTERVAL_MAX,
     * src/vset.c:723), so the bucket layout does not depend on the wall clock.
     * The base stays in the future. The +7 and +3 offsets keep the expiries off
     * the bucket ends, as the layout requires. */
    const long long BUCKET_MAX = 1LL << 13;
    long long now = (mstime() & ~(BUCKET_MAX - 1LL)) + (1LL << 20);
    bool expired = false;
    char name[32];
    robj *o = createHashObject();
    for (int i = 0; i < 50; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        hashTypeSet(o, sdsnew(name), sdsnew("v"), now + 900000 + i * 17 + 3, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    }
    for (int i = 99; i >= 0; i--) {
        snprintf(name, sizeof(name), "n%d", i);
        hashTypeSet(o, sdsnew(name), sdsnew("v"), now + 100000 + i * 13 + 7, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    }
    if (objectGetEncoding(o) != OBJ_ENCODING_HASHTABLE) hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;

    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    long long minimum = now + 100007;
    /* The far bucket is more than one window after the near one, so the
     * lower bound is the near bucket minimum. */
    ASSERT_EQ(hashTypeGetEarliestExpiry(o), minimum);
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), minimum);
    expectCheckOk();

    for (int i = 0; i < 50; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        sds field = sdsnew(name);
        EXPECT_TRUE(hashTypeDelete(o, field));
        sdsfree(field);
    }
    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));

    EXPECT_EQ(hashTypeGetEarliestExpiry(o), minimum);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), minimum);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    expectCheckOk();
}

/* The cases below call dbUpdateObjectWithVolatileItemsTracking directly, the way a command site does, and read
 * the exact cache. DEBUG HFE-INDEX-CHECK only checks that the cache is a lower bound (cache <= exact earliest field
 * expiry, or within the requeue delay), so it cannot see a cache moved to a value no field has, or added at a
 * wrong value. The helper's own assert runs here (enable_debug_assert is set
 * per test, and the fixture restores it). Expiries are anchored in the future. Each encoding gets its own key,
 * and the hash is untracked before the next one is indexed, so the index holds one hash at a time. */

/* Case 1 (expiry hint, indexed): an earlier hint moves the cache and the entry to the hint (Scenarios 1 and 3),
 * and a later hint keeps the cache and the entry (Scenario 2). Both encodings, the same rule. The hashtable
 * earlier hint passes at the base too, where the estimate happens to equal the hint. */
TEST_F(HfeIndexTest, HelperPathCase1ExpiryHint) {
    server.enable_debug_assert = 1;
    int n = 0;
    for (int ht = 0; ht <= 1; ht++) {
        for (int earlier = 1; earlier >= 0; earlier--) {
            char key[16];
            snprintf(key, sizeof(key), "h%d", ++n);
            long long t = mstime() + 1000000;
            robj *o = newAnchoredHash(key, t, ht);
            ASSERT_EQ(objectGetEncoding(o), ht ? OBJ_ENCODING_HASHTABLE : OBJ_ENCODING_LISTPACK);
            dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
            ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
            long long c = hashTypeGetTrackedExpiry(o);
            ASSERT_EQ(c, t + 100000);

            long long hint = earlier ? t + 50000 : t + 300000;
            bool expired = false;
            hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), hint, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
            dbUpdateObjectWithVolatileItemsTracking(db, o, true, c, hint);
            EXPECT_EQ(hashTypeGetTrackedExpiry(o), earlier ? t + 50000 : t + 100000);
            EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
            EXPECT_TRUE(inKvstore(o));
            expectCheckOk();
            dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
        }
    }
}

/* Case 2 (NONE hint, indexed): an expiry removed from a field, and a write that sets no expiry, both keep the
 * cache. The cache stays a lower bound for the remaining field at t + 100000 or later. Both encodings. */
TEST_F(HfeIndexTest, HelperPathCase2NoneHint) {
    server.enable_debug_assert = 1;
    int n = 0;
    for (int ht = 0; ht <= 1; ht++) {
        for (int removed = 1; removed >= 0; removed--) {
            char key[16];
            snprintf(key, sizeof(key), "h%d", ++n);
            long long t = mstime() + 1000000;
            robj *o = newAnchoredHash(key, t, ht);
            dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
            long long c = hashTypeGetTrackedExpiry(o);
            ASSERT_EQ(c, t + 100000);
            ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);

            bool expired = false;
            if (removed) {
                /* HPERSIST-like: f1 loses its TTL, no expiry is written. */
                hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
            } else {
                /* A no-op write to a field without a TTL. */
                hashTypeSet(o, sdsnew("p"), sdsnew("v9"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
            }
            dbUpdateObjectWithVolatileItemsTracking(db, o, true, c, VOLATILE_HINT_NONE);
            EXPECT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);
            EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
            EXPECT_TRUE(inKvstore(o));
            expectCheckOk();
            dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
        }
    }
}

/* Case 3, first volatile field (hashtable): a hashtable with no volatile fields gets its first TTL from the
 * command. The hint is the exact minimum, so the entry is added at the hint. The listpack form is
 * HelperPathCTransitionAddsAtHint. */
TEST_F(HfeIndexTest, HelperPathCase3FirstVolatileAddsAtHint) {
    server.enable_debug_assert = 1;
    long long t = mstime() + 1000000;
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);

    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), t + 100000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbUpdateObjectWithVolatileItemsTracking(db, o, false, VOLATILE_TRACKED_NOT_INDEXED, t + 100000);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Case 3, first volatile field (listpack): a plain listpack (no volatile fields, not indexed) gets its first TTL
 * from the command. The hint is the exact minimum, so the entry is added at the hint, not at a scan result. */
TEST_F(HfeIndexTest, HelperPathCTransitionAddsAtHint) {
    server.enable_debug_assert = 1;
    long long t = mstime() + 1000000;
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);

    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), t + 100000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbUpdateObjectWithVolatileItemsTracking(db, o, false, VOLATILE_TRACKED_NOT_INDEXED, t + 100000);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Case 3, second branch (not indexed, had volatile fields), both encodings: the hint is not the minimum, so the
 * scan must find the earliest field, here t + 100000, and not use the hint t + 200000. A NONE hint scans too. */
TEST_F(HfeIndexTest, HelperPathCase3NotIndexedScans) {
    server.enable_debug_assert = 1;
    int n = 0;
    for (int ht = 0; ht <= 1; ht++) {
        char key[16];
        snprintf(key, sizeof(key), "h%d", ++n);
        long long t = mstime() + 1000000;
        robj *o = newAnchoredHash(key, t, ht);
        dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
        ASSERT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);

        dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
        ASSERT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
        ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
        dbUpdateObjectWithVolatileItemsTracking(db, o, true, VOLATILE_TRACKED_NOT_INDEXED, t + 200000);
        EXPECT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
        EXPECT_TRUE(inKvstore(o));
        expectCheckOk();

        dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
        ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
        dbUpdateObjectWithVolatileItemsTracking(db, o, true, VOLATILE_TRACKED_NOT_INDEXED, VOLATILE_HINT_NONE);
        EXPECT_EQ(hashTypeGetTrackedExpiry(o), t + 100000);
        EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
        EXPECT_TRUE(inKvstore(o));
        expectCheckOk();
        dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
    }
}

/* Hashtable, requeued (case 1 with the requeue clause). The FIELDS active expire job re-queues an indexed hash
 * at now + ACTIVE_EXPIRE_REQUEUE_MS, so its cache (t0 + 1000) is later than its earliest field (t0 + 100), which
 * the requeue clause of hfeIndexCacheAllowed accepts. A new TTL at H = t0 + 500 is earlier than that cache, so
 * case 1 must set the cache to H. A caller that files the hash at the estimate instead moves the cache to
 * t0 + 100, and the EXPECT below catches it. */
TEST_F(HfeIndexTest, HelperPathCase1RequeuedHashtableEarlierHint) {
    server.enable_debug_assert = 1;
    long long t0 = mstime();
    server.mstime = t0;
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), t0 + 100, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), t0 + 100000, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;

    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), t0 + 100);
    dbIndexRemove(db, o, t0 + 100);
    dbIndexSet(db, o, t0 + ACTIVE_EXPIRE_REQUEUE_MS);
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), t0 + ACTIVE_EXPIRE_REQUEUE_MS);
    expectCheckOk();

    long long h = t0 + 500;
    hashTypeSet(o, sdsnew("f3"), sdsnew("v3"), h, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    dbUpdateObjectWithVolatileItemsTracking(db, o, true, t0 + ACTIVE_EXPIRE_REQUEUE_MS, h);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), h);
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    EXPECT_TRUE(inKvstore(o));
    expectCheckOk();
}

/* Debug invariant (hfeIndexCacheAllowed, db.c): a cache is allowed when it is not later than the exact earliest
 * field expiry. A hashtable's bound (hashTypeGetEarliestExpiry) is the tracked minimum of its first bucket, and a
 * removal does not raise that minimum, so the bound can sit below the exact minimum. A cache in (bound, exact] is
 * then valid, and the check must accept it. The base compares with the bound and rejects it.
 *
 * The first bucket holds 201 fields in one 16 ms bin, which is a hashtable bucket (a vector bucket holds at most
 * 127). The earliest field is removed, so the bucket minimum stays at its expiry. */
TEST_F(HfeIndexTest, CacheAllowedUsesExactMinimum) {
    server.enable_debug_assert = 1;
    /* Anchor to a multiple of the 8192 ms bucket window, as TrackRaxShrinkKeepsExactMinimum does. The +8 offset
     * keeps every field of the bin in one 16 ms bin. */
    const long long BUCKET_MAX = 1LL << 13;
    long long base = (mstime() & ~(BUCKET_MAX - 1LL)) + (1LL << 20);
    server.mstime = mstime();
    long long first = base;
    long long exact = base + 8;
    bool expired = false;
    char name[32];
    robj *o = createHashObject();
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    hashTypeSet(o, sdsnew("e0"), sdsnew("v"), first, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    for (int i = 0; i < 200; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        hashTypeSet(o, sdsnew(name), sdsnew("v"), exact, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    }
    o = objectSetKeyNameAndExpire(o, "h1", EXPIRY_NONE);
    objs[nobjs++] = o;

    dbIndexSet(db, o, hashTypeGetEarliestExpiry(o));
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 1u);
    ASSERT_EQ(hashTypeGetTrackedExpiry(o), first);
    ASSERT_TRUE(hashTypeDeleteName(o, "e0"));
    /* Precondition: the bound is stale, below the exact minimum that the test itself left in the hash. */
    ASSERT_LT(hashTypeGetEarliestExpiry(o), exact);

    EXPECT_TRUE(hfeIndexCacheAllowed(o, exact));
    EXPECT_FALSE(hfeIndexCacheAllowed(o, exact + 1));

    /* The cache moved to the exact minimum is a valid state, so DEBUG HFE-INDEX-CHECK must accept it. */
    dbIndexRemove(db, o, hashTypeGetTrackedExpiry(o));
    dbIndexSet(db, o, exact);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), exact);
    expectCheckOk();
}

/* Defrag of the index buckets (the index defrag stage, t8). The callback copies
 * bucket memory only. It never reads or moves an entry, which is the contract
 * the per-hash field defrag uses. vsetScanDefrag walks the buckets with a cursor
 * and returns 0 when the walk is done. */
static void *hfeIdxBucketCopy(void *ptr) {
    size_t size = zmalloc_usable_size(ptr);
    void *newptr = zmalloc(size);
    memcpy(newptr, ptr, size);
    zfree(ptr);
    return newptr;
}

TEST_F(HfeIndexTest, DefragWalkMovesBucketsKeepsEntries) {
    /* 100 entries stay in one VECTOR bucket. Above 127 entries the index is a
     * RAX, and vsetScanDefrag relocates RAX nodes with activeDefragAlloc, not
     * with the callback. That needs allocatorDefragInit, which this fixture
     * does not run, so the RAX path is not covered here. */
    static const int n = 100;
    long long now = mstime();
    robj **hs = (robj **)zcalloc(sizeof(robj *) * n);
    long long *exps = (long long *)zcalloc(sizeof(long long) * n);
    for (int i = 0; i < n; i++) {
        char name[32];
        snprintf(name, sizeof(name), "dfg-%d", i);
        exps[i] = now + 1000 + (long long)i * 7;
        robj *o = createHashObject();
        bool expired = false;
        hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), exps[i], HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        o = objectSetKeyNameAndExpire(o, name, EXPIRY_NONE);
        hs[i] = o;
        dbIndexSet(db, o, exps[i]);
    }
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), (size_t)n);

    /* Snapshot the entries before the walk. */
    robj **before = (robj **)zcalloc(sizeof(robj *) * n);
    int count = 0;
    vsetIterator it;
    vsetInitIterator(&db->volatile_items_by_expiry, &it);
    void *entry;
    while (vsetNext(&it, &entry)) {
        if (count < n) before[count] = dbIndexUntag(entry);
        count++;
    }
    EXPECT_EQ(count, n);

    /* Walk all the buckets, one cursor step at a time. */
    size_t cursor = 0;
    size_t steps = 0;
    do {
        cursor = hfeIndexDefragStep(&db->volatile_items_by_expiry, cursor, hfeIdxBucketCopy);
        steps++;
    } while (cursor != 0 && steps < 1000000);
    EXPECT_EQ(cursor, 0u);

    /* Same size, and every entry is still in the index as the same pointer. */
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), (size_t)n);
    robj **after = (robj **)zcalloc(sizeof(robj *) * n);
    count = 0;
    vsetInitIterator(&db->volatile_items_by_expiry, &it);
    while (vsetNext(&it, &entry)) {
        if (count < n) after[count] = dbIndexUntag(entry);
        count++;
    }
    EXPECT_EQ(count, n);
    for (int i = 0; i < n; i++) {
        bool found = false;
        for (int j = 0; j < n && !found; j++) found = (before[i] == after[j]);
        EXPECT_TRUE(found) << "entry " << i << " is missing or moved after the defrag walk";
    }

    /* Clean up: untrack every entry, then free the hashes. */
    for (int i = 0; i < n; i++) {
        EXPECT_TRUE(dbIndexRemove(db, hs[i], exps[i]));
        decrRefCount(hs[i]);
    }
    EXPECT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);
    zfree(before);
    zfree(after);
    zfree(hs);
    zfree(exps);
}

/* Scenario 4 (requeue, importing): listpack and hashtable forms. */
TEST_F(HfeIndexTest, FieldsLoopRequeuesImportingListpackHash) {
    runImportingRequeue(false);
}

TEST_F(HfeIndexTest, FieldsLoopRequeuesImportingHashtableHash) {
    runImportingRequeue(true);
}

/* Scenario 5 (requeue counter at the visit): the stat counts a requeued hash when the pass visits it, not when it
 * pops it. Three due hashes in one importing slot pop in one batch. The pass starts one second in the past with a
 * zero time limit, so it stops after its first visit. Only that hash is visited and counted. The two unvisited hashes
 * are reinserted at their estimate, and the next pass visits and counts each of them once. The hash keys share a
 * hash tag, so they map to one slot in cluster mode too. */
TEST_F(HfeIndexTest, FieldsLoopCountsRequeueAtVisit) {
    monotonicInit();
    const char *names[3] = {"{t}h1", "{t}h2", "{t}h3"};
    robj *o[3];
    sds probe = sdsnew(names[0]);
    int didx = getKVStoreIndexForKey(probe);
    sdsfree(probe);
    /* The importing flag is set only on an empty slot, so set it before the first hash joins the DB. */
    kvstoreSetIsImporting(db->keys_with_volatile_items, didx, 1);
    for (int i = 0; i < 3; i++) {
        o[i] = newHash(names[i], false);
        giveToKeyspace(o[i]);
        dbIndexSet(db, o[i], hashTypeGetEarliestExpiry(o[i]));
    }
    mstime_t saved = server.mstime;

    /* newHash sets f1 at mstime() + HFE_IDX_TTL, so every f1 is due at due_now. */
    mstime_t due_now = mstime() + HFE_IDX_TTL + 1000;
    server.mstime = due_now;
    long long before = server.stat_hfe_fields_requeued;

    /* Start in the past, so the first visit overruns the zero limit and stops the pass. */
    long visited = 0, reclaimed = 0;
    activeExpireFieldsDb(db, getMonotonicUs() - 1000000, 0, &visited, &reclaimed);
    EXPECT_EQ(visited, 1);
    EXPECT_EQ(reclaimed, 0);
    EXPECT_EQ(server.stat_hfe_fields_requeued - before, 1);

    /* The unvisited hashes are due again. Each is requeued and counted once when the next pass visits it. */
    visited = 0;
    reclaimed = 0;
    activeExpireFieldsDb(db, getMonotonicUs(), 1000000000LL, &visited, &reclaimed);
    EXPECT_EQ(visited, 2);
    EXPECT_EQ(reclaimed, 0);
    EXPECT_EQ(server.stat_hfe_fields_requeued - before, 3);
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(hashTypeGetTrackedExpiry(o[i]), due_now + ACTIVE_EXPIRE_REQUEUE_MS);
        EXPECT_EQ(hashTypeLength(o[i]), 2u);
    }
    expectCheckOk();

    /* Restore the state the import left: clear the flag and the test clock. */
    kvstoreSetIsImporting(db->keys_with_volatile_items, didx, 0);
    server.mstime = saved;
}

/* Scenario 1 (fields pass, empty index): an empty index has no due front, so the pass returns false at once, visits
 * nothing and reclaims nothing. The empty check runs before hfeIndexEarliestPossible, which asserts a non-empty index,
 * so this also fails if that check is dropped once the assert is added. */
TEST_F(HfeIndexTest, FieldsPassOnEmptyIndexVisitsNothing) {
    monotonicInit();
    long visited = 0, reclaimed = 0;
    bool timelimit = activeExpireFieldsDb(db, getMonotonicUs(), 1000000000LL, &visited, &reclaimed);
    EXPECT_FALSE(timelimit);
    EXPECT_EQ(visited, 0);
    EXPECT_EQ(reclaimed, 0);
    expectCheckOk();
}
