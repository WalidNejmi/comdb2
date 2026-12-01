#undef NDEBUG
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <comdb2_atomic.h>
/* Pull in the (include-guarded) BerkDB headers first: they end with
 * mem_override.h, which would otherwise undo the hooks below and, with
 * per-thread malloc, route allocations to comdb2's allocator. */
#include <db_config.h>
#include <db_int.h>
#undef malloc
#undef free

static __thread int fail_alloc;
static __thread size_t allocations;

static void *cache_malloc(size_t size)
{
    ++allocations;
    return fail_alloc ? NULL : malloc(size);
}

/* Include the implementation, as in cdb2api_unit, to inject allocation failure
 * and check TLS ownership without adding production-only test hooks. */
#define malloc cache_malloc
#include "../../berkdb/btree/bt_cache.c"
#undef malloc

int logmsg(loglvl level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int rc = vfprintf(stderr, fmt, ap);
    va_end(ap);
    return rc;
}

static DB test_db(unsigned char id)
{
    DB db = {0};
    db.pgsize = 4096;
    memset(db.fileid, id, sizeof(db.fileid));
    assert(crc32c(db.fileid, sizeof(db.fileid)) != 0);
    return db;
}

static void check_empty(DB *db)
{
    void *copy = NULL, *frame = NULL;
    uint16_t gen;
    uint32_t slot;
    assert(rcache_find(db, &copy, &frame, &gen, &slot) == -1);
}

static void test_dimensions(void)
{
    const int invalid[][2] = {
        {0, 4096}, {-1, 4096}, {1, 0}, {1, -4096}, {1, 4095},
        {1, 12288}, {INT_MAX, 4096}, {INT_MAX, INT_MAX}, {1, INT_MAX},
        {1, 2 * 1048576}, {16384, 4096}
    };
    DB db = test_db(1);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        rcache_init(1, 4096);
        assert(hndl != NULL);
        size_t before = allocations;
        rcache_init(invalid[i][0], invalid[i][1]);
        assert(hndl == NULL);
        assert(allocations == before);
        check_empty(&db);
        rcache_destroy();
    }

    rcache_init(1, 4096);
    fail_alloc = 1;
    rcache_init(1, 4096);
    assert(hndl == NULL);
    check_empty(&db);
    fail_alloc = 0;
    rcache_destroy();
    rcache_destroy();
    rcache_invalidate(0);

    rcache_init(257, 4096);
    assert(hndl != NULL);
    rcache_invalidate(257);
    rcache_invalidate(UINT32_MAX);
    rcache_destroy();

    for (int pgsz = 4096; pgsz <= 1048576; pgsz *= 2) {
        rcache_init(1, pgsz);
        assert(hndl != NULL);
        check_empty(&db);
        rcache_destroy();
    }
    rcache_init(257, 65536);
    assert(hndl != NULL && hndl->count == 257 && hndl->pgsz == 65536);
    rcache_destroy();
}

static void test_pages(void)
{
    DB first = test_db(1), other = test_db(2);
    unsigned char page[4096];
    memset(page, 0x5a, sizeof(page));
    void *copy = NULL, *frame = NULL;
    uint16_t gen = 0;
    uint32_t slot = UINT32_MAX;

    rcache_init(1, 4096);
    assert(hndl != NULL);
    check_empty(&first);
    assert(rcache_save(&first, page, 123) == 0);
    assert(rcache_find(&first, &copy, &frame, &gen, &slot) == 0);
    assert(frame == page && copy != page && gen == 123 && slot == 0);
    assert(memcmp(copy, page, sizeof(page)) == 0);
    page[0] = 0;
    assert(((unsigned char *)copy)[0] == 0x5a);
    assert(rcache_save(&other, page, 124) == -1);
    assert(rcache_save(&other, page, 124) == 0);
    check_empty(&first);
    assert(rcache_find(&other, &copy, &frame, &gen, &slot) == 0);
    rcache_invalidate(slot);
    check_empty(&other);
    other.pgsize = 8192;
    check_empty(&other);
    assert(rcache_save(&other, page, 1) == -1);
    rcache_destroy();
    check_empty(&first);
    assert(rcache_save(&first, page, 1) == -1);
}

enum { THREADS = 4, ITERATIONS = 2000 };
static uint32_t completed;

static void *counter_worker(void *arg)
{
    DB db = test_db((uintptr_t)arg + 1);
    unsigned char page[4096] = {0};
    void *copy, *frame;
    uint16_t gen;
    uint32_t slot;

    rcache_init(1, 4096);
    assert(hndl != NULL);
    for (int i = 0; i < ITERATIONS; ++i) {
        check_empty(&db);
        assert(rcache_save(&db, page, 1) == 0);
        assert(rcache_find(&db, &copy, &frame, &gen, &slot) == 0);
        assert(rcache_save(&db, page, 1) == -1);
        rcache_invalidate(slot);
    }
    rcache_destroy();
    ATOMIC_ADD32(completed, 1);
    return NULL;
}

static void test_counters(void)
{
    uint32_t hits = ATOMIC_LOAD32(rcache_hits);
    uint32_t miss = ATOMIC_LOAD32(rcache_miss);
    uint32_t savd = ATOMIC_LOAD32(rcache_savd);
    uint32_t invd = ATOMIC_LOAD32(rcache_invalid);
    uint32_t coll = ATOMIC_LOAD32(rcache_collide);
    pthread_t threads[THREADS];
    for (uintptr_t i = 0; i < THREADS; ++i)
        assert(pthread_create(&threads[i], NULL, counter_worker, (void *)i) == 0);
    while (ATOMIC_LOAD32(completed) != THREADS) {
        (void)ATOMIC_LOAD32(rcache_hits);
        (void)ATOMIC_LOAD32(rcache_miss);
        (void)ATOMIC_LOAD32(rcache_savd);
        (void)ATOMIC_LOAD32(rcache_invalid);
        (void)ATOMIC_LOAD32(rcache_collide);
    }
    for (int i = 0; i < THREADS; ++i)
        assert(pthread_join(threads[i], NULL) == 0);
    assert(ATOMIC_LOAD32(rcache_hits) - hits == THREADS * ITERATIONS);
    assert(ATOMIC_LOAD32(rcache_miss) - miss == THREADS * ITERATIONS);
    assert(ATOMIC_LOAD32(rcache_savd) - savd == THREADS * ITERATIONS);
    assert(ATOMIC_LOAD32(rcache_invalid) - invd == THREADS * ITERATIONS);
    assert(ATOMIC_LOAD32(rcache_collide) - coll == THREADS * ITERATIONS);
}

int main(int argc, char **argv)
{
    crc32c_init(0);
    /* Single-case modes reproduce the original defects in isolation. */
    if (argc == 2 && strcmp(argv[1], "--zero-count") == 0) {
        rcache_init(0, 4096);
        rcache_destroy();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--counters") == 0) {
        test_counters();
        return 0;
    }
    test_pages();
    if (argc != 2 || strcmp(argv[1], "--valid-only") != 0) {
        test_dimensions();
        test_counters();
    }
    printf("rcache unit PASS: hits=%u misses=%u saves=%u invalidations=%u collisions=%u\n",
           ATOMIC_LOAD32(rcache_hits), ATOMIC_LOAD32(rcache_miss),
           ATOMIC_LOAD32(rcache_savd), ATOMIC_LOAD32(rcache_invalid),
           ATOMIC_LOAD32(rcache_collide));
    return 0;
}
