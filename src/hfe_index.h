#ifndef HFE_INDEX_H
#define HFE_INDEX_H

#include "vset.h"

/* The per-DB index of hashes with volatile fields (hash field expiration), ordered by expiry.
 *
 * Why it exists: reclaim lag. Without it, the active expire of a targeted hashtable hash waited for a sampling scan:
 * p50 13.0 s, and 88 ms with the index.
 *
 * Contract. The ordering key of an entry is the hash's tracked-expiry cache (hashTypeGetTrackedExpiry), which the
 * index reads through a getter, never a copy it owns. The cache is a lower bound of the earliest field expiry, except
 * for an in-use or requeued hash, whose cache is deferred to now + ACTIVE_EXPIRE_REQUEUE_MS. The caller writes the
 * cache before every call that reads it through the getter: the position of an entry is read through the callback,
 * so a stale cache files the entry at the wrong place. The index never writes the cache, and never holds
 * VOLATILE_TRACKED_NOT_INDEXED: a hash with that cache is not in the index, and the functions below are not called
 * for it. The kvstore membership (keys_with_volatile_items) and the cache belong to the db.c entry points
 * (dbIndexSet, dbIndexRemove, dbIndexMarkNotIndexed), which call this interface after the cache is written.
 *
 * The index is held by pointer in serverDb.volatile_items_by_expiry, so that SWAPDB and flushes move it as a
 * pointer. The struct is defined in hfe_index.c. Entries are robj pointers. */
typedef struct hfeIndex hfeIndex;

/* Called by hfeIndexPopDue() for each hash it removes. Returns 1 to count the hash as popped. */
typedef int (*hfeIndexPopFunc)(robj *o, void *ctx);
/* Called by hfeIndexIterate() for each hash. Returns false to stop the walk. */
typedef bool (*hfeIndexVisitFunc)(robj *o, void *ctx);

/* Creates an empty index. */
hfeIndex *hfeIndexCreate(void);

/* Frees the buckets of the index and the index itself. The hashes are not touched. NULL is allowed. */
void hfeIndexRelease(hfeIndex *idx);

/* Adds 'o' at its cache. The cache is already written by the caller, and is never VOLATILE_TRACKED_NOT_INDEXED.
 * 'o' must not be in the index. */
void hfeIndexAdd(hfeIndex *idx, robj *o);

/* Removes 'o' filed under 'tracked', a cache value read by the caller before any write that can lose it. 'tracked'
 * is a bound that the entry was filed under, not the current cache, and is never VOLATILE_TRACKED_NOT_INDEXED.
 * Returns false when no such entry exists. */
bool hfeIndexRemove(hfeIndex *idx, robj *o, long long tracked);

/* Moves the entry of 'oldo' from 'old_expiry' to 'new_expiry', where the cache of 'newo' is already 'new_expiry',
 * or replaces the pointer after a realloc or a defrag move ('oldo' != 'newo', equal expiries). 'old_expiry' is the
 * bound the entry was filed under, and 'oldo' is never dereferenced. Returns false when the entry is not found. */
bool hfeIndexUpdate(hfeIndex *idx, robj *oldo, robj *newo, long long old_expiry, long long new_expiry);

/* The expire pass's front read and removal. When the front of the index, as a bound (hfeIndexEarliestPossible), is
 * later than 'now', or the index is empty, returns 0. Otherwise removes up to 'max_count' hashes that may be due at
 * 'now' and calls 'fn' for each, without touching the index from 'fn'. Returns the number of hashes 'fn' counted.
 * The removed hashes keep their cache, and the caller marks them not indexed. The pop goes through the vset
 * straddle-slack gate: a hash in an open hashtable bucket of more than 2048 hashes is reclaimed up to 4096 ms (half
 * the 8192 ms bucket window) after it is due. The gate is kept, because zero slack would walk the whole bucket on
 * every call. */
size_t hfeIndexPopDue(hfeIndex *idx, hfeIndexPopFunc fn, mstime_t now, size_t max_count, void *ctx);

/* The earliest expiry the index may hold, as a bound and not a cache: it is not later than any cache in the index.
 * The index must not be empty: the function asserts it. */
long long hfeIndexEarliestPossible(hfeIndex *idx);

/* The entry count and the memory of the index, in one call. Either output may be NULL. */
void hfeIndexStats(hfeIndex *idx, size_t *entries, size_t *bytes);

/* Calls 'fn' for every hash in the index, in no defined order, until it returns false. The index must not change
 * during the walk. */
void hfeIndexIterate(hfeIndex *idx, hfeIndexVisitFunc fn, void *ctx);

/* One defrag step from 'cursor', where 'defragfn' is the allocator that moves the index's own nodes. Returns the next
 * cursor, 0 when the walk is done. The caller passes activeDefragAlloc, a test passes its own allocator. */
size_t hfeIndexDefragStep(hfeIndex *idx, size_t cursor, void *(*defragfn)(void *));

#endif
