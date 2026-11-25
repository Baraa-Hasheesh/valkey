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

/* Field expiries in the future of server.mstime, and distinct from each other.
 * All are whole seconds, as a listpack cache must be. */
static const long long NOW_MS = 1000000000000LL;
static const long long EXP_A = 2000000000000LL;
static const long long EXP_B = 3000000000000LL;
static const long long EXP_C = 2500000000000LL;

static void addField(robj *o, const char *field, long long expiry) {
    sds f = sdsnew(field);
    sds v = sdsnew("value");
    bool expired_overwritten = false;
    hashTypeSet(o, f, v, expiry, HASH_SET_COPY, &expired_overwritten);
    sdsfree(f);
    sdsfree(v);
}

/* One-time process setup needed by dbAdd and the delete paths. */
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

/* A hash with one volatile field. */
static robj *makeVolatileHash(const char *field, long long expiry) {
    robj *o = createHashObject();
    addField(o, field, expiry);
    return o;
}

/* A hash with one field that has no expiry. It is never indexed. */
static robj *makePlainHash(const char *field) {
    robj *o = createHashObject();
    addField(o, field, EXPIRY_NONE);
    return o;
}

/* Returns true when the error reply names the key as key "<name>" (sdscatrepr
 * quoting) and contains the failed check letter. */
static bool errorNamesKeyAndCheck(sds err, const char *name, const char *check) {
    if (!err) return false;
    sds needle = sdscatprintf(sdsempty(), "key \"%s\"", name);
    bool ok = strstr(err, needle) != NULL && strstr(err, check) != NULL;
    sdsfree(needle);
    return ok;
}

class HashVolatileCheckTest : public ::testing::Test {
  protected:
    void SetUp() override {
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
    }
};

/* R18 positive: a DB with indexed listpack hashes, an unindexed hash and a
 * hashtable-encoded indexed hash passes the check. */
TEST_F(HashVolatileCheckTest, ConsistentDbPasses) {
    serverDb *db = setupOneDb();
    robj *ka = keyObj("a");
    robj *kb = keyObj("b");
    robj *kp = keyObj("p");
    robj *a = makeVolatileHash("f1", EXP_A);
    robj *b = makeVolatileHash("f1", EXP_B);
    robj *p = makePlainHash("f1");
    dbAdd(db, ka, &a);
    dbAdd(db, kb, &b);
    dbAdd(db, kp, &p);
    ASSERT_EQ(kvstoreSize(db->keys_with_volatile_items), 2u);

    sds err = dbCheckVolatileIndex(db);
    EXPECT_EQ(err, (sds)NULL);
    if (err) sdsfree(err);
    decrRefCount(ka);
    decrRefCount(kb);
    decrRefCount(kp);
}

/* R18 negative 1: the tracked expiry of an indexed hash is later than its
 * estimate. The check must report (c) and name the key. */
TEST_F(HashVolatileCheckTest, CacheLaterThanEstimateFailsC) {
    serverDb *db = setupOneDb();
    robj *key = keyObj("h");
    robj *h = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &h);
    ASSERT_EQ(dbCheckVolatileIndex(db), (sds)NULL);

    /* Move the field earlier without tracking it, so the cache (EXP_B) is
     * later than the estimate (EXP_A). */
    hashTypeSetTrackedExpiry(h, EXP_B);
    sds err = dbCheckVolatileIndex(db);
    EXPECT_TRUE(errorNamesKeyAndCheck(err, "h", "(c)")) << "reply: " << (err ? err : "(null)");
    if (err) sdsfree(err);
    decrRefCount(key);
}

/* R18 negative 2: an entry is removed from the volatile-key kvstore without
 * untracking the hash. The check must fail (the sizes differ, so it reports
 * (a)). */
TEST_F(HashVolatileCheckTest, KvstoreEntryRemovedWithoutUntrackFailsA) {
    serverDb *db = setupOneDb();
    robj *key = keyObj("h");
    robj *h = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &h);
    ASSERT_EQ(dbCheckVolatileIndex(db), (sds)NULL);

    EXPECT_TRUE(kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(h)));
    sds err = dbCheckVolatileIndex(db);
    EXPECT_TRUE(err != NULL && strstr(err, "(a)") != NULL) << "reply: " << (err ? err : "(null)");
    if (err) sdsfree(err);
    decrRefCount(key);
}

/* R18 negative 3, count 0: an unindexed listpack hash keeps a leading metadata
 * header with no volatile field left. The check must report (e) and name the
 * key. The hash is indexed first, then its last volatile field is persisted
 * (count 0, cache still set), and the hash is removed from both index
 * structures without clearing the cache. dbUntrackKeyWithVolatileItems cannot
 * be used here: it clears the cache, which deletes a count-0 header. The two
 * removals below are the first two steps of that function, without the clear. */
TEST_F(HashVolatileCheckTest, UnindexedListpackHeaderCountZeroFailsE) {
    serverDb *db = setupOneDb();
    robj *key = keyObj("h");
    robj *h = makeVolatileHash("f1", EXP_A);
    dbAdd(db, key, &h);
    ASSERT_EQ(kvstoreSize(db->keys_with_volatile_items), 1u);

    addField(h, "f1", EXPIRY_NONE); /* header stays, count 0, cache still set */
    ASSERT_FALSE(hashTypeHasVolatileFields(h));
    ASSERT_NE(hashTypeGetTrackedExpiry(h), EXPIRY_NONE);
    kvstoreHashtableDelete(db->keys_with_volatile_items, 0, objectGetKey(h));
    vsetRemoveEntry(&db->volatile_items_by_expiry, hashTypeIndexGetExpiry, hashTypeIndexTag(h));
    ASSERT_EQ(kvstoreSize(db->keys_with_volatile_items), 0u);
    ASSERT_EQ(vsetSize(&db->volatile_items_by_expiry), 0u);

    sds err = dbCheckVolatileIndex(db);
    EXPECT_TRUE(errorNamesKeyAndCheck(err, "h", "(e)")) << "reply: " << (err ? err : "(null)");
    if (err) sdsfree(err);
    decrRefCount(key);
}

/* R18 negative 3, count greater than 0: an unindexed listpack hash that still
 * has a volatile field. The check reports the key with (d), because
 * hashTypeHasVolatileFields is checked before the header test (e) in
 * dbCheckVolatileIndex. The spec for this case said (e); see the notes. */
TEST_F(HashVolatileCheckTest, UnindexedListpackHeaderCountPositiveFailsD) {
    serverDb *db = setupOneDb();
    robj *key = keyObj("h");
    robj *h = makeVolatileHash("f1", EXP_A);
    addField(h, "f2", EXPIRY_NONE);
    dbAdd(db, key, &h);
    dbUntrackKeyWithVolatileItems(db, h);
    ASSERT_TRUE(hashTypeHasVolatileFields(h));

    sds err = dbCheckVolatileIndex(db);
    EXPECT_TRUE(errorNamesKeyAndCheck(err, "h", "(d)")) << "reply: " << (err ? err : "(null)");
    if (err) sdsfree(err);
    decrRefCount(key);
}
