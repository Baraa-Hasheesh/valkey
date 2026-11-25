/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "entry.h"
#include "kvstore.h"
#include "server.h"
#include "vset.h"
}

extern "C" {
void createSharedObjects(void);
void moduleInitModulesSystem(void);
}

/* The tracked-expiry accessors are weak so that, on a tree without them, each
 * test fails with a clear message instead of the binary failing to link. */
extern "C" {
long long hashTypeGetTrackedExpiry(robj *o) __attribute__((weak));
long long hashTypeEstimatedEarliestExpiry(robj *o) __attribute__((weak));
}

static bool trackedApiPresent(void) {
    return hashTypeGetTrackedExpiry && hashTypeEstimatedEarliestExpiry;
}

/* Field expiries in the future of server.mstime, and distinct from each other. */
static const long long NOW_MS = 1000000000000LL;
static const long long EXP_A = 2000000000000LL;
static const long long EXP_B = 3000000000000LL;
static const long long EXP_C = 2500000000000LL;
static const long long EXP_EARLIER = 1500000000000LL; /* earlier than EXP_A, EXP_B, EXP_C */
/* Between EXP_EARLIER and the other expiries: pops only the entry at EXP_EARLIER. */
static const long long POP_NOW = 1600000000000LL;

static void addField(robj *o, const char *field, long long expiry) {
    sds f = sdsnew(field);
    sds v = sdsnew("value");
    bool expired_overwritten = false;
    hashTypeSet(o, f, v, expiry, HASH_SET_COPY, &expired_overwritten);
    sdsfree(f);
    sdsfree(v);
}

/* One-time process setup needed by dbAdd and the delete paths (notifications,
 * shared objects, the module keyspace subscriber list). */
static void initServerOnce(void) {
    static bool done = false;
    if (done) return;
    done = true;
    monotonicInit();
    createSharedObjects();
    moduleInitModulesSystem();
}

/* A single-DB server with the keyspace, expires, volatile-key kvstores and the
 * index, created the way createDatabase creates them. Each test calls this
 * first and does not free the DB. */
static serverDb *setupOneDb(void) {
    initServerOnce();
    server.hash_max_listpack_entries = 128;
    server.hash_max_listpack_value = 64;
    server.mstime = NOW_MS;
    server.cluster_enabled = 0;
    server.lazyfree_lazy_server_del = 0;
    server.dbnum = 1;
    server.db = (serverDb **)zcalloc(sizeof(serverDb *));
    serverDb *db = (serverDb *)zcalloc(sizeof(serverDb));
    db->id = 0;
    int flags = KVSTORE_ALLOCATE_HASHTABLES_ON_DEMAND;
    db->keys = kvstoreCreate(&kvstoreKeysHashtableType, 0, flags);
    db->expires = kvstoreCreate(&kvstoreExpiresHashtableType, 0, flags);
    db->keys_with_volatile_items = kvstoreCreate(&kvstoreExpiresHashtableType, 0, flags);
    vsetInit(&db->volatile_items_by_expiry);
    server.db[0] = db;
    return db;
}

static robj *keyObj(const char *name) {
    return createStringObject(name, strlen(name));
}

/* A hash with one volatile field. The value is complete before it is added. */
static robj *makeVolatileHash(const char *field, long long expiry) {
    robj *o = createHashObject();
    addField(o, field, expiry);
    return o;
}

static size_t indexSize(serverDb *db) {
    return vsetSize(&db->volatile_items_by_expiry);
}

/* The index holds tagged entries (bit 0 set), so untag each entry before the
 * comparison with the robj pointer. Pointers are compared only, never read, so
 * this is safe for an object that was freed by the operation under test. */
static bool indexContains(serverDb *db, robj *o) {
    vsetIterator it;
    void *entry = NULL;
    bool found = false;
    vsetInitIterator(&db->volatile_items_by_expiry, &it);
    while (vsetNext(&it, &entry)) {
        if (((uintptr_t)entry & ~(uintptr_t)1) == (uintptr_t)o) found = true;
    }
    vsetResetIterator(&it);
    return found;
}

static unsigned long long volatileKeys(serverDb *db) {
    return kvstoreSize(db->keys_with_volatile_items);
}

/* Pops the entries whose stored expiry is before 'now', through the index's own
 * ordering. Records the untagged robj pointers in popped_entries. */
static void *popped_entries[8];
static size_t popped_count;

static int recordPopped(void *entry, void *ctx) {
    (void)ctx;
    if (popped_count < 8) popped_entries[popped_count] = (void *)((uintptr_t)entry & ~(uintptr_t)1);
    popped_count++;
    return 0;
}

static size_t popExpired(serverDb *db, long long now) {
    popped_count = 0;
    return vsetRemoveExpired(&db->volatile_items_by_expiry, hashTypeIndexGetExpiry, recordPopped, now, 8, NULL);
}

class HashVolatileIndexTest : public ::testing::Test {
  protected:
    void SetUp() override {
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
    }
};

/* Scenario 1: the first volatile field makes the hash a member of the kvstore
 * and the index, and the cache holds the estimate. */
TEST_F(HashVolatileIndexTest, AddFirstVolatileHashTracksAndIndexes) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    EXPECT_EQ(volatileKeys(db), 1u);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_TRUE(indexContains(db, o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), hashTypeEstimatedEarliestExpiry(o));
    EXPECT_NE(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(key);
}

/* Scenario 2: when the last volatile field goes (here through HPERSIST), the
 * hash leaves both structures and the cache is cleared. */
TEST_F(HashVolatileIndexTest, RemoveLastVolatileFieldUntracks) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    ASSERT_EQ(indexSize(db), 1u);
    addField(o, "f1", EXPIRY_NONE); /* persists the only volatile field */
    dbUpdateObjectWithVolatileItemsTracking(db, o);
    EXPECT_EQ(volatileKeys(db), 0u);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_FALSE(indexContains(db, o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(key);
}

/* Scenario 3: with three indexed hashes, moving one field expiry earlier
 * repositions the hash. A later remove of that hash must then succeed. */
TEST_F(HashVolatileIndexTest, MoveEarlierRepositionsAndRemoveSucceeds) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kc = keyObj("c");
    robj *a = makeVolatileHash("f1", EXP_B);
    robj *b = makeVolatileHash("f1", EXP_A);
    robj *c = makeVolatileHash("f1", EXP_C);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kc, &c);
    ASSERT_EQ(indexSize(db), 3u);

    addField(a, "f1", EXP_EARLIER);
    dbUpdateObjectWithVolatileItemsTracking(db, a);
    EXPECT_EQ(indexSize(db), 3u);
    EXPECT_TRUE(indexContains(db, a));
    EXPECT_EQ(hashTypeGetTrackedExpiry(a), hashTypeEstimatedEarliestExpiry(a));
    EXPECT_LE(hashTypeGetTrackedExpiry(a), EXP_EARLIER);

    dbUntrackKeyWithVolatileItems(db, a);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_FALSE(indexContains(db, a));
    EXPECT_TRUE(indexContains(db, b));
    EXPECT_TRUE(indexContains(db, c));
    EXPECT_EQ(volatileKeys(db), 2u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(a), EXPIRY_NONE);
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kc);
}

/* Scenario 3, ordering: after the move, the index's own order puts 'a' first.
 * Popping everything before POP_NOW must return 'a' alone, and not 'b' or 'c'. A
 * reposition that is missing would leave 'a' behind 'b' and pop nothing. */
TEST_F(HashVolatileIndexTest, MoveEarlierPopsRepositionedFirst) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kc = keyObj("c");
    robj *a = makeVolatileHash("f1", EXP_B);
    robj *b = makeVolatileHash("f1", EXP_A);
    robj *c = makeVolatileHash("f1", EXP_C);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kc, &c);
    ASSERT_EQ(indexSize(db), 3u);

    addField(a, "f1", EXP_EARLIER);
    dbUpdateObjectWithVolatileItemsTracking(db, a);
    ASSERT_EQ(indexSize(db), 3u);

    size_t removed = popExpired(db, POP_NOW);
    EXPECT_EQ(removed, 1u);
    EXPECT_EQ(popped_count, 1u);
    if (popped_count >= 1) {
        EXPECT_EQ((uintptr_t)popped_entries[0], (uintptr_t)a);
    }
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_FALSE(indexContains(db, a));
    EXPECT_TRUE(indexContains(db, b));
    EXPECT_TRUE(indexContains(db, c));
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kc);
}

/* Scenario 4: moving a field expiry later does nothing to the index. The
 * tracked value is a lower bound and stays as it was. */
TEST_F(HashVolatileIndexTest, MoveLaterKeepsTrackedValue) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    long long before = hashTypeGetTrackedExpiry(o);
    addField(o, "f1", EXP_B);
    dbUpdateObjectWithVolatileItemsTracking(db, o);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(indexSize(db), 1u);
    decrRefCount(key);
}

/* Scenario 5: adding an indexed hash again with an earlier estimate repositions
 * it (size unchanged, cache at the new estimate), and the later remove succeeds. */
TEST_F(HashVolatileIndexTest, ReAddWithEarlierEstimateRepositions) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kc = keyObj("c");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_C);
    robj *c = makeVolatileHash("f1", EXP_B);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kc, &c);
    ASSERT_EQ(indexSize(db), 3u);

    addField(c, "f2", EXP_EARLIER);
    dbTrackKeyWithVolatileItems(db, c);
    EXPECT_EQ(indexSize(db), 3u);
    EXPECT_EQ(volatileKeys(db), 3u);
    EXPECT_TRUE(indexContains(db, c));
    EXPECT_EQ(hashTypeGetTrackedExpiry(c), hashTypeEstimatedEarliestExpiry(c));
    EXPECT_LE(hashTypeGetTrackedExpiry(c), EXP_EARLIER);

    dbUntrackKeyWithVolatileItems(db, c);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_FALSE(indexContains(db, c));
    EXPECT_TRUE(indexContains(db, a));
    EXPECT_TRUE(indexContains(db, b));
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kc);
}

/* Scenario 5, no-op half: a re-add whose estimate is not earlier keeps the cache
 * as it was, and does not duplicate the entry. */
TEST_F(HashVolatileIndexTest, ReAddWithLaterEstimateKeepsCache) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    long long before = hashTypeGetTrackedExpiry(o);
    /* Move the only volatile field later, so the estimate is later than the cache. */
    addField(o, "f1", EXP_B);
    dbTrackKeyWithVolatileItems(db, o);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_EQ(volatileKeys(db), 1u);
    EXPECT_TRUE(indexContains(db, o));
    dbUntrackKeyWithVolatileItems(db, o);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_EQ(volatileKeys(db), 0u);
    decrRefCount(key);
}

/* Scenario 5 and 11: adding an already indexed hash again is a no-op, and so is
 * removing a hash twice. */
TEST_F(HashVolatileIndexTest, DoubleAddAndDoubleRemoveAreNoops) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    long long before = hashTypeGetTrackedExpiry(o);
    dbTrackKeyWithVolatileItems(db, o);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_TRUE(indexContains(db, o));
    EXPECT_EQ(volatileKeys(db), 1u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);

    dbUntrackKeyWithVolatileItems(db, o);
    dbUntrackKeyWithVolatileItems(db, o);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_FALSE(indexContains(db, o));
    EXPECT_EQ(volatileKeys(db), 0u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(key);
}

/* Scenario 6: converting an indexed listpack hash to a hashtable keeps its
 * membership and its tracked value. */
TEST_F(HashVolatileIndexTest, ConvertIndexedHashKeepsMembership) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *o = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &o);
    long long before = hashTypeGetTrackedExpiry(o);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_EQ(volatileKeys(db), 1u);
    EXPECT_TRUE(indexContains(db, o));
    decrRefCount(key);
}

/* Scenario 7: relocating an indexed robj through setExpire keeps membership and
 * the tracked value. The old pointer is never read after the call. */
static void checkSetExpireRelocates(int encoding) {
    serverDb *db = setupOneDb();
    robj *key = keyObj("h1");
    robj *old = makeVolatileHash("f1", EXP_A);
    if (encoding == OBJ_ENCODING_HASHTABLE) hashTypeConvert(old, OBJ_ENCODING_HASHTABLE);
    dbAdd(db, key, &old);
    long long before = hashTypeGetTrackedExpiry(old);
    robj *o = old;
    /* Keep a second indexed hash, so the index is not a single entry. */
    robj *kb = keyObj("b");
    robj *b = makeVolatileHash("f1", EXP_B);
    dbAdd(db, kb, &b);
    ASSERT_EQ(indexSize(db), 2u);

    /* setExpire may reallocate the robj to add the expire field. */
    robj *n = setExpire(NULL, db, key, NOW_MS + 100000);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_EQ(volatileKeys(db), 2u);
    EXPECT_TRUE(indexContains(db, n));
    if (n != o) {
        EXPECT_FALSE(indexContains(db, o));
    }
    EXPECT_EQ(hashTypeGetTrackedExpiry(n), before);
    EXPECT_TRUE(indexContains(db, b));

    dbUntrackKeyWithVolatileItems(db, n);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_FALSE(indexContains(db, n));
    EXPECT_EQ(volatileKeys(db), 1u);
    decrRefCount(kb);
    decrRefCount(key);
}

TEST_F(HashVolatileIndexTest, RelocatedListpackHashKeepsMembership) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    checkSetExpireRelocates(OBJ_ENCODING_LISTPACK);
}

TEST_F(HashVolatileIndexTest, RelocatedHashtableHashKeepsMembership) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    checkSetExpireRelocates(OBJ_ENCODING_HASHTABLE);
}

/* Scenario 10: overwriting an indexed hash through dbReplaceValue with a hash that
 * has a volatile field makes the new value the indexed one. Both other entries
 * stay removable afterwards. */
TEST_F(HashVolatileIndexTest, ReplaceWithVolatileValueRetracksNewValue) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kh = keyObj("h");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_C);
    robj *h = makeVolatileHash("f1", EXP_B);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kh, &h);
    ASSERT_EQ(indexSize(db), 3u);

    robj *v2 = makeVolatileHash("f1", EXP_EARLIER);
    dbReplaceValue(db, kh, &v2);
    EXPECT_EQ(indexSize(db), 3u);
    EXPECT_EQ(volatileKeys(db), 3u);
    EXPECT_TRUE(indexContains(db, v2));
    EXPECT_EQ(hashTypeGetTrackedExpiry(v2), hashTypeEstimatedEarliestExpiry(v2));

    dbUntrackKeyWithVolatileItems(db, a);
    dbUntrackKeyWithVolatileItems(db, b);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_TRUE(indexContains(db, v2));
    EXPECT_EQ(volatileKeys(db), 1u);
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kh);
}

/* Scenario 10, second half: overwriting an indexed hash with a plain hash (no
 * TTLs) removes the old entry and does not index the new value. */
TEST_F(HashVolatileIndexTest, ReplaceWithPlainValueRemovesOldEntry) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kh = keyObj("h");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_C);
    robj *h = makeVolatileHash("f1", EXP_B);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kh, &h);
    ASSERT_EQ(indexSize(db), 3u);

    robj *v2 = createHashObject();
    addField(v2, "f1", EXPIRY_NONE);
    addField(v2, "f2", EXPIRY_NONE);
    dbReplaceValue(db, kh, &v2);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_EQ(volatileKeys(db), 2u);
    EXPECT_FALSE(indexContains(db, v2));
    EXPECT_TRUE(indexContains(db, a));
    EXPECT_TRUE(indexContains(db, b));

    dbUntrackKeyWithVolatileItems(db, a);
    dbUntrackKeyWithVolatileItems(db, b);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_EQ(volatileKeys(db), 0u);
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kh);
}

/* Scenario 12: dbDelete of an indexed hash removes it from both structures, and
 * the other two stay in place. */
TEST_F(HashVolatileIndexTest, DbDeleteRemovesFromBothStructures) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kc = keyObj("c");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_B);
    robj *c = makeVolatileHash("f1", EXP_C);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kc, &c);
    ASSERT_EQ(indexSize(db), 3u);

    EXPECT_EQ(dbDelete(db, kb), 1);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_EQ(volatileKeys(db), 2u);
    EXPECT_FALSE(indexContains(db, b));
    EXPECT_TRUE(indexContains(db, a));
    EXPECT_TRUE(indexContains(db, c));
    decrRefCount(ka);
    decrRefCount(kc);
}

/* Scenario 13: a hash with no field TTLs, before and after, is never indexed. */
TEST_F(HashVolatileIndexTest, NoTtlHashIsNotIndexed) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *key = keyObj("plain");
    robj *o = createHashObject();
    addField(o, "f1", EXPIRY_NONE);
    addField(o, "f2", EXPIRY_NONE);
    dbAdd(db, key, &o);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_EQ(volatileKeys(db), 0u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(key);
}

/* Scenario 14: untracking an indexed listpack hash with volatile fields left
 * (count > 0) keeps the field TTLs and the encoding, clears only the cache and the
 * membership. Tracking it again restores the entry at the estimate. */
TEST_F(HashVolatileIndexTest, UntrackAndReTrackListpackWithVolatileFields) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kh = keyObj("h");
    robj *a = makeVolatileHash("f1", EXP_C);
    robj *h = makeVolatileHash("f1", EXP_A);
    addField(h, "f2", EXP_B);
    dbAdd(db, ka, &a);
    dbAdd(db, kh, &h);
    ASSERT_EQ(indexSize(db), 2u);
    ASSERT_EQ(objectGetEncoding(h), OBJ_ENCODING_LISTPACK);

    dbUntrackKeyWithVolatileItems(db, h);
    EXPECT_TRUE(hashTypeHasVolatileFields(h));
    EXPECT_EQ(hashTypeGetTrackedExpiry(h), EXPIRY_NONE);
    EXPECT_EQ(objectGetEncoding(h), OBJ_ENCODING_LISTPACK);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_FALSE(indexContains(db, h));
    EXPECT_EQ(volatileKeys(db), 1u);

    dbTrackKeyWithVolatileItems(db, h);
    EXPECT_EQ(indexSize(db), 2u);
    EXPECT_TRUE(indexContains(db, h));
    EXPECT_EQ(volatileKeys(db), 2u);
    EXPECT_EQ(hashTypeGetTrackedExpiry(h), hashTypeEstimatedEarliestExpiry(h));
    EXPECT_NE(hashTypeGetTrackedExpiry(h), EXPIRY_NONE);
    decrRefCount(ka);
    decrRefCount(kh);
}

/* Scenario 15: a count-0 indexed listpack (its last volatile field persisted by a
 * write that did not call the tracking hook, so the cache is still set) leaves
 * both structures when it is deleted. */
TEST_F(HashVolatileIndexTest, CountZeroIndexedHashLeavesOnDelete) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kh = keyObj("h");
    robj *a = makeVolatileHash("f1", EXP_C);
    robj *h = makeVolatileHash("f1", EXP_A);
    dbAdd(db, ka, &a);
    dbAdd(db, kh, &h);
    ASSERT_EQ(indexSize(db), 2u);

    addField(h, "f1", EXPIRY_NONE); /* count 0, cache still set, no tracking call */
    EXPECT_FALSE(hashTypeHasVolatileFields(h));
    EXPECT_NE(hashTypeGetTrackedExpiry(h), EXPIRY_NONE);

    EXPECT_EQ(dbDelete(db, kh), 1);
    EXPECT_EQ(indexSize(db), 1u);
    EXPECT_EQ(volatileKeys(db), 1u);
    EXPECT_FALSE(indexContains(db, h));
    EXPECT_TRUE(indexContains(db, a));
    decrRefCount(ka);
}

/* Scenario 9 (sync): emptying the DB structure leaves no entries in either
 * the kvstore or the index. The second argument is the DB id, not a count. */
TEST_F(HashVolatileIndexTest, EmptyDbStructureSyncClearsIndex) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_B);
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    ASSERT_EQ(indexSize(db), 2u);
    emptyDbStructure(server.db, 0, 0, NULL);
    EXPECT_EQ(indexSize(db), 0u);
    EXPECT_EQ(volatileKeys(db), 0u);
    decrRefCount(ka);
    decrRefCount(kb);
}
