/* The ordered per-DB index of hashes with volatile fields. See hfe_index.h for the contract. */

#include "server.h"
#include "hfe_index.h"

/* The cache is written before the vset call, because the vset reads the position through this callback. */
static long long hfeIndexGetExpiry(const void *entry) {
    return hashTypeGetTrackedExpiry(dbIndexUntag(entry));
}

void hfeIndexInit(hfeIndex *idx) {
    vsetInit(idx);
}

void hfeIndexClear(hfeIndex *idx) {
    vsetClear(idx);
}

void hfeIndexAdd(hfeIndex *idx, robj *o) {
    serverAssert(hashTypeGetTrackedExpiry(o) != VOLATILE_TRACKED_NOT_INDEXED);
    bool added = vsetAddEntry(idx, hfeIndexGetExpiry, dbIndexTag(o));
    serverAssert(added);
}

bool hfeIndexRemove(hfeIndex *idx, robj *o, long long tracked) {
    serverAssert(tracked != VOLATILE_TRACKED_NOT_INDEXED);
    return vsetRemoveEntryWithExpiry(idx, hfeIndexGetExpiry, dbIndexTag(o), tracked);
}

bool hfeIndexUpdate(hfeIndex *idx, robj *oldo, robj *newo, long long old_expiry, long long new_expiry) {
    serverAssert(old_expiry != VOLATILE_TRACKED_NOT_INDEXED && new_expiry != VOLATILE_TRACKED_NOT_INDEXED);
    return vsetUpdateEntry(idx, hfeIndexGetExpiry, dbIndexTag(oldo), dbIndexTag(newo), old_expiry, new_expiry);
}

typedef struct {
    hfeIndexPopFunc fn;
    void *ctx;
} hfeIndexPopCtx;

static int hfeIndexPopAdapter(void *entry, void *ctx) {
    hfeIndexPopCtx *pc = ctx;
    return pc->fn(dbIndexUntag(entry), pc->ctx);
}

size_t hfeIndexPopDue(hfeIndex *idx, hfeIndexPopFunc fn, mstime_t now, size_t max_count, void *ctx) {
    if (!vsetIsValid(idx) || vsetIsEmpty(idx)) return 0;
    if (vsetEarliestPossibleExpiry(idx, hfeIndexGetExpiry) > now) return 0;
    hfeIndexPopCtx pc = {fn, ctx};
    return vsetRemoveExpired(idx, hfeIndexGetExpiry, hfeIndexPopAdapter, now, max_count, &pc);
}

long long hfeIndexEarliestPossible(hfeIndex *idx) {
    serverAssert(!vsetIsEmpty(idx));
    return vsetEarliestPossibleExpiry(idx, hfeIndexGetExpiry);
}

void hfeIndexStats(hfeIndex *idx, size_t *entries, size_t *bytes) {
    if (entries) *entries = vsetSize(idx);
    if (bytes) *bytes = vsetMemUsage(idx);
}

void hfeIndexIterate(hfeIndex *idx, hfeIndexVisitFunc fn, void *ctx) {
    vsetIterator it;
    void *entry;
    vsetInitIterator(idx, &it);
    while (vsetNext(&it, &entry)) {
        if (!fn(dbIndexUntag(entry), ctx)) break;
    }
    vsetResetIterator(&it);
}

size_t hfeIndexDefragStep(hfeIndex *idx, size_t cursor, void *(*defragfn)(void *)) {
    return vsetScanDefrag(idx, cursor, defragfn);
}
