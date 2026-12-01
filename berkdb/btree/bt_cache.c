#include <db_config.h>
#include <db_int.h>
#include <btree/bt_cache.h>
#include <comdb2_atomic.h>
#include <crc32c.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <signal.h>
#include <logmsg.h>

uint32_t rcache_hits;
uint32_t rcache_miss;
uint32_t rcache_savd;
uint32_t rcache_invalid;
uint32_t rcache_collide;

typedef struct {
	uint8_t fileid[DB_FILE_ID_LEN];
	uint16_t gen;
	uint32_t hitmiss;
	void *bfpool_pg;
	void *cached_pg;
} CacheSlot;

typedef struct {
	size_t pgsz;
	size_t count;
	CacheSlot slots[];
} CacheHndl;

static __thread CacheHndl *hndl = NULL;

/* Bound optional per-worker storage as well as checking size_t arithmetic. */
#define RCACHE_MAX_BYTES (64U * 1024 * 1024)

void
rcache_init(int count, int pgsz)
{
	rcache_destroy();
#ifdef __x86_64
	if (count <= 0 || pgsz < 4096 || !IS_VALID_PAGESIZE(pgsz)) {
		logmsg(LOGMSG_ERROR, "%s invalid dimensions: count=%d pgsz=%d\n",
		    __func__, count, pgsz);
		return;
	}
	size_t nslots = (size_t)count;
	size_t slot_bytes = sizeof(CacheSlot) + (size_t)pgsz;
	if (nslots > (SIZE_MAX - sizeof(CacheHndl)) / slot_bytes) {
		logmsg(LOGMSG_ERROR, "%s allocation size overflow\n", __func__);
		return;
	}
	size_t bytes = sizeof(CacheHndl) + slot_bytes * nslots;
	if (bytes > RCACHE_MAX_BYTES) {
		logmsg(LOGMSG_ERROR, "%s allocation exceeds 64 MiB: %zu bytes\n",
		    __func__, bytes);
		return;
	}

	CacheHndl *cache = malloc(bytes);
	if (cache == NULL) {
		logmsg(LOGMSG_ERROR, "%s malloc failed:%zu bytes\n", __func__, bytes);
		return;
	}
	cache->count = nslots;
	cache->pgsz = (size_t)pgsz;
	uint8_t *pages = (uint8_t *)&cache->slots[nslots];

	for (size_t i = 0; i < nslots; ++i) {
		CacheSlot *slot = &cache->slots[i];
		memset(slot, 0, sizeof(*slot));
		slot->cached_pg = pages;
		pages += pgsz;
	}
	hndl = cache;
#endif
}

static inline void
hash_fileid(void *fileid, uint32_t * crc, uint32_t * hash)
{
	*crc = crc32c(fileid, DB_FILE_ID_LEN);
	*hash = *crc % hndl->count;
}

void
rcache_destroy(void)
{
    if (hndl) {
        free(hndl);
        hndl = NULL;
    }
}

int
rcache_find(DB *dbp, void **cached_pg, void **bfpool_pg,
    uint16_t * gen, uint32_t * slot_ptr)
{
	if (hndl == NULL || dbp->pgsize > hndl->pgsz)
		return -1;
	uint32_t crc, slot;

	hash_fileid(dbp->fileid, &crc, &slot);
	if (crc == 0)
		return -1;
	CacheSlot *cache = &hndl->slots[slot];

	if (cache->bfpool_pg
	    && memcmp(cache->fileid, dbp->fileid, DB_FILE_ID_LEN) == 0) {
		*cached_pg = cache->cached_pg;
		*bfpool_pg = cache->bfpool_pg;
		*gen = cache->gen;
		*slot_ptr = slot;
		ATOMIC_ADD32(rcache_hits, 1);
		if (cache->hitmiss < 256)
			++cache->hitmiss;
		return 0;
	}
	ATOMIC_ADD32(rcache_miss, 1);
	return -1;
}

int
rcache_save(DB *dbp, void *page, uint16_t gen)
{
	if (hndl == NULL || dbp->pgsize > hndl->pgsz)
		return -1;
	uint32_t crc, slot;

	hash_fileid(dbp->fileid, &crc, &slot);
	if (crc == 0)
		return -1;
	CacheSlot *cache = &hndl->slots[slot];

	if (cache->bfpool_pg) {
		ATOMIC_ADD32(rcache_collide, 1);
		--cache->hitmiss;
		if (cache->hitmiss) {	// slot in active use
			return -1;
		}
	}
	cache->hitmiss = 1;
	cache->bfpool_pg = page;
	cache->gen = gen;
	memcpy(cache->cached_pg, page, dbp->pgsize);
	memcpy(cache->fileid, dbp->fileid, DB_FILE_ID_LEN);
	ATOMIC_ADD32(rcache_savd, 1);
	return 0;
}

void
rcache_invalidate(uint32_t slot)
{
	if (hndl == NULL || slot >= hndl->count) {
		logmsg(LOGMSG_ERROR, "%s invalid slot: %u\n", __func__, slot);
		return;
	}
	hndl->slots[slot].bfpool_pg = NULL;

	ATOMIC_ADD32(rcache_invalid, 1);
}
