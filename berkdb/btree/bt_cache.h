#ifndef INCLUDE_BT_CACHE_H
#define INCLUDE_BT_CACHE_H

struct __db;
void rcache_init(int count, int pgsz);
void rcache_destroy(void);
/* Storage only: callers must not dereference bfpool_pg after releasing its
 * buffer-pool pin and page lock. Search uses ordinary descent until a safe
 * root-copy validation protocol is available. */
int rcache_find(struct __db *, void **cached_pg, void **bfpool_pg,
	uint16_t * gen, uint32_t * slot);
int rcache_save(struct __db *, void *page, uint16_t gen);
void rcache_invalidate(uint32_t slot);

#define GET_BH_GEN(pg) (*(uint16_t *)((uint8_t *)pg - (offsetof(BH, buf) - offsetof(BH, generation))))

#endif //INCLUDE_BT_CACHE_H
