/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

extern "C" {
#include "entry.h"
#include "listpack.h"
#include "server.h"
#include "vset.h"
}

/* The tracked-expiry accessors are declared weak so that, on a tree without
 * them, each test fails with a clear message instead of the whole gtest binary
 * failing to link. */
extern "C" {
long long hashTypeGetTrackedExpiry(robj *o) __attribute__((weak));
void hashTypeSetTrackedExpiry(robj *o, long long expiry) __attribute__((weak));
long long hashTypeEstimatedEarliestExpiry(robj *o) __attribute__((weak));
long long hashTypeVolatileHeaderCount(const unsigned char *header) __attribute__((weak));
size_t hashHashtableTypeMetadataSize(void);
int lpValidateIntegrityAndDups(unsigned char *lp, size_t size, int pairs, int allow_metadata);
}

static bool trackedApiPresent(void) {
    return hashTypeGetTrackedExpiry && hashTypeSetTrackedExpiry && hashTypeEstimatedEarliestExpiry &&
           hashTypeVolatileHeaderCount;
}

/* Field expiries well after any test clock, and whole seconds where the test
 * does not state otherwise. */
static const long long EXP_A = 2000000000000LL; /* 2033-05-18 */
static const long long EXP_B = 3000000000000LL;
static const long long TRACKED_5000S = 5000000LL;
static const long long MAX_STORABLE_MS = 4294967294000LL; /* (2^32 - 2) seconds */

static long long testEntryExpiry(const void *e) {
    return entryGetExpiry((const entry *)e);
}

static void addField(robj *o, const char *field, long long expiry) {
    sds f = sdsnew(field);
    sds v = sdsnew("value");
    bool expired_overwritten = false;
    hashTypeSet(o, f, v, expiry, HASH_SET_COPY, &expired_overwritten);
    sdsfree(f);
    sdsfree(v);
}

/* The leading tagged entry of a listpack hash, or NULL when there is none. */
static unsigned char *volatileHeader(robj *o) {
    unsigned char *p = lpStart((unsigned char *)objectGetVal(o));
    return lpIsMetadata(p) ? p : NULL;
}

class HashTrackedExpiryTest : public ::testing::Test {
  protected:
    void SetUp() override {
        server.hash_max_listpack_entries = 128;
        server.hash_max_listpack_value = 64;
    }
};

/* ---- Hashtable encoding (R3) ---- */

/* Creation site at hashTypeConvertListpack: a converted hash with no volatile
 * fields reads NONE, not the zero-filled metadata. */
TEST_F(HashTrackedExpiryTest, ConvertedHashtableStartsNone) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXPIRY_NONE);
    addField(o, "f2", EXPIRY_NONE);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    ASSERT_EQ(objectGetEncoding(o), OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeVolatileCount(o), 0);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    EXPECT_EQ(hashTypeEstimatedEarliestExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* Creation site at hashTypeDup (hashtable branch): the duplicate reads NONE
 * even when the source is tracked. */
TEST_F(HashTrackedExpiryTest, HashtableDupResetsTrackedToNone) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S * 1000);
    robj *dup = hashTypeDup(o);
    EXPECT_EQ(hashTypeGetTrackedExpiry(dup), EXPIRY_NONE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S * 1000);
    decrRefCount(dup);
    decrRefCount(o);
}

/* Hashtable storage is in ms, so a non-whole-second value reads back unchanged. */
TEST_F(HashTrackedExpiryTest, HashtableTrackedIsExactMs) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    hashTypeSetTrackedExpiry(o, 1234567);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 1234567);
    hashTypeSetTrackedExpiry(o, EXPIRY_NONE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* The estimate on a hashtable hash is what vsetEstimatedEarliestExpiry returns
 * for the field vset. */
TEST_F(HashTrackedExpiryTest, HashtableEstimateIsVsetEstimate) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_B);
    addField(o, "f2", EXP_A);
    addField(o, "f3", EXPIRY_NONE);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    vset *set = (vset *)hashtableMetadata((hashtable *)objectGetVal(o));
    ASSERT_TRUE(vsetIsValid(set));
    EXPECT_EQ(hashTypeEstimatedEarliestExpiry(o), vsetEstimatedEarliestExpiry(set, testEntryExpiry));
    EXPECT_NE(hashTypeEstimatedEarliestExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* The hashtable metadata holds the vset plus the tracked value. */
TEST_F(HashTrackedExpiryTest, HashtableMetadataSizeIncludesTracked) {
    EXPECT_EQ(hashHashtableTypeMetadataSize(), sizeof(vset) + sizeof(long long));
}

/* ---- Listpack encoding: getter, setter, header (R2, D1, D3) ---- */

/* Count N with tracked set: the header packs (stored << 31) | N, stored being
 * whole seconds plus one. */
TEST_F(HashTrackedExpiryTest, ListpackTrackedWithCountPacksHeader) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    EXPECT_EQ(hashTypeVolatileCount(o), 2);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S);
    EXPECT_TRUE(hashTypeHasVolatileFields(o));
    unsigned char *header = volatileHeader(o);
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(hashTypeVolatileHeaderCount(header), 2);
    EXPECT_EQ(lpGetMetadataValue(header), (((5000LL + 1) << 31) | 2));
    decrRefCount(o);
}

/* Replacing a tracked value keeps the count. */
TEST_F(HashTrackedExpiryTest, ListpackReplaceTrackedKeepsCount) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    hashTypeSetTrackedExpiry(o, 6000000);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 6000000);
    EXPECT_EQ(hashTypeVolatileCount(o), 1);
    decrRefCount(o);
}

/* Count 0 with tracked set: header kept, no volatile fields. */
TEST_F(HashTrackedExpiryTest, ListpackCountZeroTrackedKeepsHeader) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    EXPECT_NE(volatileHeader(o), nullptr);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_EQ(hashTypeVolatileCount(o), 0);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S);
    decrRefCount(o);
}

/* Count 0 with tracked unset: the header is removed, as today. */
TEST_F(HashTrackedExpiryTest, ListpackCountZeroUntrackedRemovesHeader) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    hashTypeSetTrackedExpiry(o, EXPIRY_NONE);
    EXPECT_EQ(volatileHeader(o), nullptr);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    decrRefCount(o);
}

/* Clearing tracked with count N > 0 keeps the header, and the payload is the
 * plain count again. */
TEST_F(HashTrackedExpiryTest, ListpackClearTrackedKeepsPlainCount) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    hashTypeSetTrackedExpiry(o, EXPIRY_NONE);
    unsigned char *header = volatileHeader(o);
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(lpGetMetadataValue(header), 2);
    EXPECT_EQ(hashTypeVolatileCount(o), 2);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* Deleting the last volatile field with tracked set keeps the header (D3). */
TEST_F(HashTrackedExpiryTest, ListpackDeleteLastVolatileKeepsTrackedHeader) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    sds f = sdsnew("f1");
    EXPECT_TRUE(hashTypeDelete(o, f));
    sdsfree(f);
    EXPECT_EQ(hashTypeVolatileCount(o), 0);
    EXPECT_FALSE(hashTypeHasVolatileFields(o));
    EXPECT_NE(volatileHeader(o), nullptr);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S);
    hashTypeSetTrackedExpiry(o, EXPIRY_NONE);
    EXPECT_EQ(volatileHeader(o), nullptr);
    decrRefCount(o);
}

/* Setting a value on a listpack with no header creates a count-0 header. */
TEST_F(HashTrackedExpiryTest, ListpackSetCreatesHeaderWithCountZero) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "plain", EXPIRY_NONE);
    EXPECT_EQ(volatileHeader(o), nullptr);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    ASSERT_NE(volatileHeader(o), nullptr);
    EXPECT_EQ(hashTypeVolatileCount(o), 0);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S);
    decrRefCount(o);
}

/* Conversion keeps the getter value equal before and after (R18). */
TEST_F(HashTrackedExpiryTest, ListpackConversionKeepsTracked) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeSetTrackedExpiry(o, 7000000);
    long long before = hashTypeGetTrackedExpiry(o);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), before);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 7000000);
    decrRefCount(o);
}

/* Conversion of an untracked listpack stays NONE. */
TEST_F(HashTrackedExpiryTest, ListpackConversionUntrackedStaysNone) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeConvert(o, OBJ_ENCODING_HASHTABLE);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* Rounding: a ms value that is not whole seconds reads back as its floor. */
TEST_F(HashTrackedExpiryTest, ListpackTrackedRoundsDownToSeconds) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    hashTypeSetTrackedExpiry(o, 5000500);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 5000000);
    hashTypeSetTrackedExpiry(o, 5000999);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), 5000000);
    decrRefCount(o);
}

/* Edges: count 2^31 - 1 fits, and stored seconds at 2^32 - 2 round-trip. A value
 * beyond the range clamps down and never up. */
TEST_F(HashTrackedExpiryTest, ListpackPackingEdges) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    const long MAX_COUNT = 2147483647L; /* 2^31 - 1 */
    hashTypeUpdateVolatileCount(o, MAX_COUNT);
    EXPECT_EQ(hashTypeVolatileCount(o), MAX_COUNT);

    hashTypeSetTrackedExpiry(o, MAX_STORABLE_MS);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), MAX_STORABLE_MS);
    EXPECT_EQ(hashTypeVolatileCount(o), MAX_COUNT);
    unsigned char *header = volatileHeader(o);
    ASSERT_NE(header, nullptr);
    EXPECT_GE(lpGetMetadataValue(header), 0);
    EXPECT_EQ(hashTypeVolatileHeaderCount(header), MAX_COUNT);

    hashTypeSetTrackedExpiry(o, 1000000000000000LL);
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), MAX_STORABLE_MS);
    EXPECT_EQ(hashTypeVolatileCount(o), MAX_COUNT);
    decrRefCount(o);
}

/* Estimate on a listpack is the minimum field expiry, NONE without volatile fields. */
TEST_F(HashTrackedExpiryTest, ListpackEstimateIsMinimumFieldExpiry) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "plain", EXPIRY_NONE);
    EXPECT_EQ(hashTypeEstimatedEarliestExpiry(o), EXPIRY_NONE);
    addField(o, "f1", EXP_B);
    addField(o, "f2", EXP_A);
    EXPECT_EQ(hashTypeEstimatedEarliestExpiry(o), EXP_A);
    decrRefCount(o);
}

/* A tracked value with count 0 still estimates NONE. */
TEST_F(HashTrackedExpiryTest, ListpackEstimateNoneWithCountZeroTracked) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    EXPECT_EQ(hashTypeEstimatedEarliestExpiry(o), EXPIRY_NONE);
    decrRefCount(o);
}

/* Dup of a tracked volatile listpack: the duplicate reads NONE, the count
 * matches, and the source is unchanged. */
TEST_F(HashTrackedExpiryTest, ListpackDupResetsTracked) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    robj *dup = hashTypeDup(o);
    EXPECT_EQ(hashTypeGetTrackedExpiry(dup), EXPIRY_NONE);
    EXPECT_EQ(hashTypeVolatileCount(dup), hashTypeVolatileCount(o));
    EXPECT_EQ(hashTypeGetTrackedExpiry(o), TRACKED_5000S);
    decrRefCount(dup);
    decrRefCount(o);
}

/* ---- RDB validator reads the header count through the new unpacking (R24) ---- */

/* A header carrying tracked bits must still validate against its per-field
 * expiry entries. */
TEST_F(HashTrackedExpiryTest, ValidatorAcceptsTrackedHeader) {
    if (!trackedApiPresent()) FAIL() << "tracked-expiry accessors are not defined";
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeSetTrackedExpiry(o, TRACKED_5000S);
    unsigned char *zl = (unsigned char *)objectGetVal(o);
    EXPECT_EQ(lpValidateIntegrityAndDups(zl, lpBytes(zl), 1, 1), 1);
    decrRefCount(o);
}

/* Keep-working: an untracked header validates as before. */
TEST_F(HashTrackedExpiryTest, ValidatorAcceptsUntrackedHeader) {
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    unsigned char *zl = (unsigned char *)objectGetVal(o);
    EXPECT_EQ(lpValidateIntegrityAndDups(zl, lpBytes(zl), 1, 1), 1);
    decrRefCount(o);
}

/* Keep-working: a header count that disagrees with the entries is still rejected. */
TEST_F(HashTrackedExpiryTest, ValidatorRejectsCountMismatch) {
    robj *o = createHashObject();
    addField(o, "f1", EXP_A);
    addField(o, "f2", EXP_B);
    hashTypeUpdateVolatileCount(o, 1);
    unsigned char *zl = (unsigned char *)objectGetVal(o);
    EXPECT_EQ(lpValidateIntegrityAndDups(zl, lpBytes(zl), 1, 1), 0);
    decrRefCount(o);
}
