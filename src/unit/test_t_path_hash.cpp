/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "server.h"
size_t hashHashtableTypeMetadataSize(void);
int lpValidateIntegrityAndDups(unsigned char *lp, size_t size, int pairs, int allow_metadata);
}

TEST(PathHashTest, CountPrefixesAcrossCompressedEdgesAndBinaryPaths) {
    robj *o = createPathHashObject();
    pathHashObject *tree = (pathHashObject *)objectGetVal(o);
    unsigned char paths[][4] = {{0}, {'a'}, {'a', 'b'}, {'a', 'b', 'c', 'd'}, {'a', 'b', 'x'}, {0, 255}};
    size_t lengths[] = {0, 1, 2, 4, 3, 2};
    EXPECT_EQ(pathHashTypeCount(o, NULL, 0), 0u);
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        raxInsert(tree->index, paths[i], lengths[i], createHashObject(), NULL);
    }
    EXPECT_EQ(pathHashTypeCount(o, NULL, 0), 6u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"a", 1), 4u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abc", 3), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abcd", 4), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"abcde", 5), 0u);
    EXPECT_EQ(pathHashTypeCount(o, paths[5], 1), 1u);
    EXPECT_EQ(pathHashTypeCount(o, paths[5], 2), 1u);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"z", 1), 0u);
    void *removed = NULL;
    EXPECT_EQ(raxRemove(tree->index, paths[2], lengths[2], &removed), 1);
    decrRefCount((robj *)removed);
    EXPECT_EQ(pathHashTypeCount(o, (const unsigned char *)"ab", 2), 2u);
    decrRefCount(o);
}

/* Tracked expiry cache (see hashTypeGetTrackedExpiry in t_hash.c).
 * The fixture gives the hashes real listpack limits. The gtest binary does not
 * set them, so without this every hash would start as a hashtable. */
#define TRACKED_TEST_FIELD_EXPIRY 100000000LL

/* hashTypeDelete does not take the field, so the caller frees it. */
static bool hashTypeDeleteName(robj *o, const char *name) {
    sds field = sdsnew(name);
    bool deleted = hashTypeDelete(o, field);
    sdsfree(field);
    return deleted;
}

class HashTrackedExpiry : public ::testing::Test {
  protected:
    size_t saved_entries;
    size_t saved_value;
    void SetUp() override {
        saved_entries = server.hash_max_listpack_entries;
        saved_value = server.hash_max_listpack_value;
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
    }
    void TearDown() override {
        server.hash_max_listpack_entries = saved_entries;
        server.hash_max_listpack_value = saved_value;
    }
};

/* Builds a listpack-encoded hash with one volatile field. */
static void makeVolatileListpack(robj **out) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    *out = o;
}

/* Builds a hashtable-encoded hash with one volatile field. The conversion
 * happens only after the listpack encoding is checked. */
static void makeVolatileHashtable(robj **out) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    *out = o;
}

/* The hashtable metadata holds one pointer to the tracked-expiry block, which
 * exists only while the hash has a vset. Every hashtable hash pays this size. */
TEST_F(HashTrackedExpiry, HashtableMetadataIsOnePointer) {
    EXPECT_EQ(hashHashtableTypeMetadataSize(), sizeof(void *));
    EXPECT_EQ(hashWithVolatileItemsHashtableType.getMetadataSize(), sizeof(void *));
}

TEST_F(HashTrackedExpiry, HashtableSentinelAtVsetInitAndReadBack) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    hashTypeSetTrackedExpiry(o, 12345);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 12345);
    decrRefCount(o);
}

/* Removing one of two volatile fields keeps the vset valid, so the cache is
 * unchanged (scenario 2 of the PS, the writer only changes the count). */
TEST_F(HashTrackedExpiry, HashtableRemoveOneOfTwoVolatileLeavesTrackedValue) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    bool expired = false;
    hashTypeSet(o, sdsnew("f2"), sdsnew("v2"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSetTrackedExpiry(o, 12345);
    EXPECT_EQ(hashTypeDeleteName(o, "f1"), true);
    EXPECT_TRUE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeLength(o), 2u);
    EXPECT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 12345);
    decrRefCount(o);
}

/* Removing the last volatile field empties the vset, and the existing code then
 * releases it (hashTypeFreeVolatileSet, t_hash.c). The cache goes with the vset,
 * so it reads as the sentinel. This conflicts with PS scenario 2 ("the hash still
 * has a valid vset"), so the reviewer must rule on it; see TESTS.md notes. */
TEST_F(HashTrackedExpiry, HashtableRemoveLastVolatileReadsSentinel) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    hashTypeSetTrackedExpiry(o, 12345);
    EXPECT_EQ(hashTypeDeleteName(o, "f1"), true);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeLength(o), 1u);
    EXPECT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, ListpackFirstVolatileFieldCacheInPlace) {
    robj *o = NULL;
    makeVolatileListpack(&o);
    unsigned char *zl = (unsigned char *)objectGetVal(o);
    size_t bytes = lpBytes(zl);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);

    hashTypeSetTrackedExpiry(o, 1234567890123LL);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 1234567890123LL);
    EXPECT_EQ((unsigned char *)objectGetVal(o), zl);
    EXPECT_EQ(lpBytes(zl), bytes);
    /* The tracked entry is the second leading tagged entry: the tag byte, then
     * the fixed 64-bit integer form (LP_ENCODING_64BIT_INT and 8 bytes). */
    unsigned char *tracked = lpGetLeadingMetadata(zl, 1);
    ASSERT_NE(tracked, (unsigned char *)NULL);
    ASSERT_TRUE(lpIsMetadata(tracked));
    EXPECT_EQ(tracked[1], LP_ENCODING_64BIT_INT);
    /* The deep validator, with metadata allowed, accepts the non-minimal payload. */
    EXPECT_EQ(lpValidateIntegrity(zl, lpBytes(zl), NULL, NULL, 1), 1);

    hashTypeSetTrackedExpiry(o, VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ((unsigned char *)objectGetVal(o), zl);
    EXPECT_EQ(lpBytes(zl), bytes);
    tracked = lpGetLeadingMetadata(zl, 1);
    ASSERT_NE(tracked, (unsigned char *)NULL);
    ASSERT_TRUE(lpIsMetadata(tracked));
    EXPECT_EQ(tracked[1], LP_ENCODING_64BIT_INT);
    EXPECT_EQ(lpValidateIntegrity(zl, lpBytes(zl), NULL, NULL, 1), 1);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, ListpackLastVolatileRemovalMatchesNeverVolatile) {
    robj *plain = createHashObject();
    bool expired = false;
    hashTypeSet(plain, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(plain), OBJ_ENCODING_LISTPACK);
    unsigned char *plain_zl = (unsigned char *)objectGetVal(plain);
    size_t plain_bytes = lpBytes(plain_zl);

    robj *o = createHashObject();
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeSetTrackedExpiry(o, 999999);
    EXPECT_EQ(hashTypeDeleteName(o, "f1"), true);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeVolatileCount(o), 0);
    unsigned char *zl = (unsigned char *)objectGetVal(o);
    EXPECT_EQ(lpBytes(zl), plain_bytes);
    EXPECT_EQ(memcmp(zl, plain_zl, plain_bytes), 0);
    decrRefCount(o);
    decrRefCount(plain);
}

TEST_F(HashTrackedExpiry, ListpackToHashtableKeepsTrackedValue) {
    robj *o = NULL;
    makeVolatileListpack(&o);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeSetTrackedExpiry(o, 999999);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(o->encoding, OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 999999);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, NonVolatileListpackToHashtableGivesSentinel) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p"), sdsnew("v0"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, DupOfVolatileListpackResetsCopyOnly) {
    robj *o = NULL;
    makeVolatileListpack(&o);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeSetTrackedExpiry(o, 999999);
    robj *copy = hashTypeDup(o);
    ASSERT_EQ(objectGetEncoding(copy), OBJ_ENCODING_LISTPACK);
    EXPECT_EQ(hashTypeGetTrackedExpiry(copy), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 999999);
    EXPECT_EQ(lpBytes((unsigned char *)objectGetVal(copy)), lpBytes((unsigned char *)objectGetVal(o)));

    /* With the source reset to the sentinel, the copy must be byte-identical. */
    hashTypeSetTrackedExpiry(o, VOLATILE_TRACKED_NOT_INDEXED);
    size_t bytes = lpBytes((unsigned char *)objectGetVal(o));
    EXPECT_EQ(lpBytes((unsigned char *)objectGetVal(copy)), bytes);
    EXPECT_EQ(memcmp(objectGetVal(copy), objectGetVal(o), bytes), 0);
    decrRefCount(copy);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, PathHashDupResetsCopyOnly) {
    robj *o = createPathHashObject();
    pathHashObject *tree = (pathHashObject *)objectGetVal(o);
    robj *h = NULL;
    makeVolatileListpack(&h);
    hashTypeSetTrackedExpiry(h, 999999);
    raxInsert(tree->index, (unsigned char *)"a", 1, h, NULL);
    robj *copy = pathHashTypeDup(o);
    pathHashObject *ctree = (pathHashObject *)objectGetVal(copy);
    void *found = NULL;
    EXPECT_EQ(raxFind(ctree->index, (unsigned char *)"a", 1, &found), 1);
    robj *ch = (robj *)found;
    EXPECT_EQ(hashTypeGetTrackedExpiry(ch), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ(hashTypeGetTrackedExpiry(h), 999999);
    decrRefCount(copy);
    decrRefCount(o);
}

/* Load-time invariant (finding #3): a raw hash listpack with leading metadata
 * is accepted only if its tracked entry is the 64-bit form that the writer
 * produces. The writer never emits a raw listpack with a count header and no
 * tracked entry, nor a minimally encoded tracked entry, so both must be rejected
 * whether the loader rejects all leading metadata or normalizes the entry. */
TEST_F(HashTrackedExpiry, LoadRejectsNonMinimalTrackedEntry) {
    unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
    uint64_t enclen = 0;
    unsigned char *lp = lpNew(0);
    lp = lpAppend(lp, (unsigned char *)"f", 1);
    lp = lpAppend(lp, (unsigned char *)"v", 1);
    /* Per-field expiry after the field/value pair, so the count matches. */
    lpEncodeIntegerGetType(TRACKED_TEST_FIELD_EXPIRY + 1, intenc, &enclen);
    lp = lpInsertMetadata(lp, intenc, (uint32_t)enclen, lp + lpBytes(lp) - 1, LP_BEFORE, NULL);
    /* Count header, minimally encoded. */
    lpEncodeIntegerGetType(1, intenc, &enclen);
    lp = lpInsertMetadata(lp, intenc, (uint32_t)enclen, lpStart(lp), LP_BEFORE, NULL);
    /* Second leading entry, minimally encoded (not the 64-bit form). */
    lpEncodeIntegerGetType(5, intenc, &enclen);
    lp = lpInsertMetadata(lp, intenc, (uint32_t)enclen, lpStart(lp), LP_AFTER, NULL);
    EXPECT_EQ(lpValidateIntegrityAndDups(lp, lpBytes(lp), 1, 1), 0);
    lpFree(lp);
}

TEST_F(HashTrackedExpiry, LoadRejectsMissingTrackedEntry) {
    unsigned char intenc[LP_MAX_INT_ENCODING_LEN];
    uint64_t enclen = 0;
    unsigned char *lp = lpNew(0);
    lp = lpAppend(lp, (unsigned char *)"f", 1);
    lp = lpAppend(lp, (unsigned char *)"v", 1);
    lpEncodeIntegerGetType(TRACKED_TEST_FIELD_EXPIRY + 1, intenc, &enclen);
    lp = lpInsertMetadata(lp, intenc, (uint32_t)enclen, lp + lpBytes(lp) - 1, LP_BEFORE, NULL);
    /* Count header only, no second leading entry. */
    lpEncodeIntegerGetType(1, intenc, &enclen);
    lp = lpInsertMetadata(lp, intenc, (uint32_t)enclen, lpStart(lp), LP_BEFORE, NULL);
    EXPECT_EQ(lpValidateIntegrityAndDups(lp, lpBytes(lp), 1, 1), 0);
    lpFree(lp);
}

/* Tracked-expiry block lifecycle (task t1-hash-block). The metadata of a
 * hashtable hash is one pointer to the block. The block exists only while the
 * hash has a vset, so the pointer must be NULL otherwise. The pointer is read
 * directly from the hashtable metadata, since the block type is private to
 * t_hash.c. */
static void *volatileBlockOf(robj *o) {
    return *(void **)hashtableMetadata((hashtable *)objectGetVal(o));
}

/* Builds a hashtable-encoded hash with fields and no field TTL. */
static void makeNoTTLHashtable(robj **out) {
    robj *o = createHashObject();
    bool expired = false;
    hashTypeSet(o, sdsnew("p1"), sdsnew("v1"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    hashTypeSet(o, sdsnew("p2"), sdsnew("v2"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_LISTPACK);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    *out = o;
}

TEST_F(HashTrackedExpiry, BlockAbsentWithoutVolatileFields) {
    robj *o = NULL;
    makeNoTTLHashtable(&o);
    EXPECT_EQ(volatileBlockOf(o), (void *)NULL);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    EXPECT_EQ(hashtableGetType((hashtable *)objectGetVal(o)), &hashHashtableType);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, BlockCreatedByFirstVolatileField) {
    robj *o = NULL;
    makeNoTTLHashtable(&o);
    EXPECT_EQ(volatileBlockOf(o), (void *)NULL);
    bool expired = false;
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    EXPECT_NE(volatileBlockOf(o), (void *)NULL);
    EXPECT_EQ(hashtableGetType((hashtable *)objectGetVal(o)), &hashWithVolatileItemsHashtableType);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, BlockFreedWhenLastVolatileFieldDeleted) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    EXPECT_NE(volatileBlockOf(o), (void *)NULL);
    EXPECT_EQ(hashTypeDeleteName(o, "f1"), true);
    EXPECT_EQ(volatileBlockOf(o), (void *)NULL);
    EXPECT_EQ(hashtableGetType((hashtable *)objectGetVal(o)), &hashHashtableType);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, BlockFreedWhenLastVolatileFieldPersisted) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    EXPECT_NE(volatileBlockOf(o), (void *)NULL);
    bool expired = false;
    /* Setting the field again with no TTL is the update path that drops its TTL. */
    hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), EXPIRY_NONE, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(volatileBlockOf(o), (void *)NULL);
    EXPECT_EQ(hashtableGetType((hashtable *)objectGetVal(o)), &hashHashtableType);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, BlockGainAndLoseCyclesLeaveNoStalePointer) {
    robj *o = NULL;
    makeNoTTLHashtable(&o);
    bool expired = false;
    for (int i = 0; i < 5; i++) {
        hashTypeSet(o, sdsnew("f1"), sdsnew("v1"), mstime() + TRACKED_TEST_FIELD_EXPIRY, HASH_SET_TAKE_FIELD | HASH_SET_TAKE_VALUE, &expired);
        EXPECT_NE(volatileBlockOf(o), (void *)NULL);
        EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
        EXPECT_EQ(hashTypeDeleteName(o, "f1"), true);
        EXPECT_EQ(volatileBlockOf(o), (void *)NULL);
    }
    EXPECT_EQ(hashTypeLength(o), 2u);
    EXPECT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    decrRefCount(o);
}

TEST_F(HashTrackedExpiry, BlockDupGivesCopyItsOwnBlock) {
    robj *o = NULL;
    makeVolatileHashtable(&o);
    void *src_block = volatileBlockOf(o);
    ASSERT_NE(src_block, (void *)NULL);
    robj *copy = hashTypeDup(o);
    ASSERT_EQ(objectGetEncoding(copy), OBJ_ENCODING_HASHTABLE);
    void *copy_block = volatileBlockOf(copy);
    EXPECT_NE(copy_block, (void *)NULL);
    EXPECT_NE(copy_block, src_block);
    /* Freeing the copy must leave the source block in place. */
    decrRefCount(copy);
    EXPECT_EQ(volatileBlockOf(o), src_block);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), VOLATILE_TRACKED_NOT_INDEXED);
    decrRefCount(o);
}
