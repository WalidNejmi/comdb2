/*
   Copyright 2026, Bloomberg Finance L.P.

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
 */

/*
 * Batched leaf prefetch (dbinc/pfleaf.h).  For each key of a batch, descend
 * the btree through the interior pages the buffer pool has, without reading
 * any page, to the page number of the leaf that holds the key.  Then start a
 * read of every such leaf that is not cached, read them all at once
 * (os_aio.c) and put each page in the pool as its read ends (mp_aread.c).
 *
 *   keys ---> interior pages, cached only ---> leaf page numbers
 *                    | a page not cached                |
 *                    v                                  v
 *            DB_PFLEAF_INTERIOR            leaves not cached: one batch
 *            (the caller looks the         of reads into pool buffers,
 *             key up as before)            each completed as it ends
 */

#include "db_config.h"

#include <sys/types.h>
#include <errno.h>
#include <string.h>

#include "db_int.h"
#include "dbinc/db_page.h"
#include "dbinc/db_shash.h"
#include "dbinc/btree.h"
#include "dbinc/lock.h"
#include "dbinc/mp.h"
#include "dbinc/pfleaf.h"

#include "comdb2_atomic.h"

static struct db_pfleaf_stats pfl_stats;

/* compare key to entry indx of internal page h, as __bam_cmp does; an
   overflow key would need a read: DB_FIRST_MISS */
static int
bam_pfleaf_cmp(DB *dbp, const DBT *key, PAGE *h, db_indx_t indx,
    int (*func)(DB *, const DBT *, const DBT *), int *cmpp)
{
	BINTERNAL *bi;
	DBT pg_dbt;
	u_int32_t len;

	/* the first key of an internal page sorts below any key */
	if (indx == 0) {
		*cmpp = 1;
		return (0);
	}
	bi = GET_BINTERNAL(dbp, h, indx);
	if (B_TYPE(bi) == B_OVERFLOW)
		return (DB_FIRST_MISS);
	memset(&pg_dbt, 0, sizeof(pg_dbt));
	pg_dbt.data = bi->data;
	pg_dbt.size = bi->len;
	if (func == __bam_defcmp) {
		len = key->size > pg_dbt.size ? pg_dbt.size : key->size;
		*cmpp = memcmp(key->data, pg_dbt.data, len);
		if (*cmpp == 0)
			*cmpp = (long)key->size - (long)pg_dbt.size;
	} else
		*cmpp = func(dbp, key, &pg_dbt);
	return (0);
}

/*
 * __bam_pfleaf --
 *	The page number of the leaf of the btree of cursor dbc where key
 *	is, or would be inserted, found as __bam_search finds it (read locks
 *	coupled down the tree) but through cached pages only.  0 with *leafp
 *	set: the leaf, which may or may not be cached; 0 with PGNO_INVALID:
 *	the root is the leaf, so it is cached.  DB_FIRST_MISS: a page above
 *	the leaf is not cached.  Else the error of a lock or a bad page.
 *
 *	No lock is kept on the leaf: a split or a free of it before it is
 *	read only makes the prefetch read a page that is no longer needed.
 */
int
__bam_pfleaf(DBC *dbc, const DBT *key, db_pgno_t *leafp)
{
	BTREE *t;
	BTREE_CURSOR *cp;
	DB *dbp;
	DB_LOCK lock;
	DB_MPOOLFILE *mpf;
	PAGE *h;
	db_indx_t base, indx, lim;
	db_pgno_t pg;
	int cmp, ret;
	int (*func)(DB *, const DBT *, const DBT *);

	dbp = dbc->dbp;
	mpf = dbp->mpf;
	cp = (BTREE_CURSOR *)dbc->internal;
	t = dbp->bt_internal;
	func = t->bt_compare;
	*leafp = PGNO_INVALID;
	h = NULL;

	pg = cp->root;
	if ((ret = __db_lget(dbc, 0, pg, DB_LOCK_READ, 0, &lock)) != 0)
		return (ret);
	if ((ret = __memp_fget(mpf, &pg, DB_MPOOL_PROBE, &h)) != 0) {
		h = NULL;
		goto done;
	}
	for (;;) {
		if (TYPE(h) == P_LBTREE || TYPE(h) == P_LDUP ||
		    TYPE(h) == P_LRECNO) {
			/* only the root can be reached as a leaf */
			ret = 0;
			goto done;
		}
		if (TYPE(h) != P_IBTREE || h->level <= LEAFLEVEL) {
			ret = EINVAL;
			goto done;
		}

		/* binary search of the internal page, as __bam_search */
		for (base = 0, lim = NUM_ENT(h); lim != 0; lim >>= 1) {
			indx = base + (lim >> 1);
			if ((ret = bam_pfleaf_cmp(dbp,
			    key, h, indx, func, &cmp)) != 0)
				goto done;
			if (cmp == 0) {
				base = indx + O_INDX;
				break;
			}
			if (cmp > 0) {
				base = indx + O_INDX;
				--lim;
			}
		}
		indx = base > 0 ? base - O_INDX : base;
		pg = GET_BINTERNAL(dbp, h, indx)->pgno;

		if (h->level == LEAFLEVEL + 1) {
			*leafp = pg;
			ret = 0;
			goto done;
		}

		(void)__memp_fput(mpf, h, 0);
		h = NULL;
		if ((ret = __db_lget(dbc,
		    LCK_COUPLE_ALWAYS, pg, DB_LOCK_READ, 0, &lock)) != 0) {
			(void)__LPUT(dbc, lock);
			return (ret);
		}
		if ((ret = __memp_fget(mpf, &pg, DB_MPOOL_PROBE, &h)) != 0) {
			h = NULL;
			goto done;
		}
	}

done:	if (h != NULL)
		(void)__memp_fput(mpf, h, 0);
	(void)__LPUT(dbc, lock);
	return (ret);
}

/* the reads of a batch */
struct pfl_batch {
	DB *dbp[DB_PFLEAF_MAX];
	db_pgno_t pgno[DB_PFLEAF_MAX];
	BH *bhp[DB_PFLEAF_MAX];	/* allocated, then started */
	int ok[DB_PFLEAF_MAX];	/* PFL_* */
	struct __os_aio_io io[DB_PFLEAF_MAX];
	int rd[DB_PFLEAF_MAX];	/* the read of io[i] */
};
#define	PFL_NOTREAD	-1	/* not read: the caller looks the key up */
#define	PFL_FAILED	0	/* the read failed: dropped */
#define	PFL_READ	1	/* in the pool */
#define	PFL_CACHED	2	/* came into the pool meanwhile */

/* a read ended: put its page in the pool, or drop it */
static void
pfl_done(void *arg, int i)
{
	struct pfl_batch *b;
	int j;

	b = arg;
	j = b->rd[i];
	b->ok[j] = __memp_aread_end(b->dbp[j], b->bhp[j], b->io[i].res) ?
	    PFL_READ : b->io[i].res == -EAGAIN ? PFL_NOTREAD : PFL_FAILED;
}

/*
 * __db_pfleaf_batch --
 *	Prefetch the leaves of the n keys of v (at most DB_PFLEAF_MAX), each
 *	in its btree v[i].dbp, under page locks of locker lockerid, and set
 *	each v[i].status.  The keys left DB_PFLEAF_SYNC or DB_PFLEAF_INTERIOR
 *	were not looked up.  Every read has ended when this returns.
 */
int
__db_pfleaf_batch(DB_ENV *dbenv, u_int32_t lockerid, struct db_pfleaf *v,
    int n)
{
	static const int status[] = { DB_PFLEAF_SYNC, DB_PFLEAF_FAILED,
	    DB_PFLEAF_READ, DB_PFLEAF_CACHED };
	struct pfl_batch b;
	DBC *dbc;
	DBT key;
	BH *bhp;
	DB_MPOOLFILE *mpf;
	db_pgno_t leaf[DB_PFLEAF_MAX];
	int rd[DB_PFLEAF_MAX]; /* the read of key i, or -1 */
	int i, j, nrd, nio, ret;

	COMPQUIET(dbenv, NULL);
	if (n <= 0 || n > DB_PFLEAF_MAX)
		return (EINVAL);
	ATOMIC_ADD64(pfl_stats.batches, 1);

	/* the leaves, before any read starts: the reads hold buffer mutexes
	   that a descent could wait for */
	for (i = 0; i < n; i++) {
		v[i].status = DB_PFLEAF_SYNC;
		rd[i] = -1;
		leaf[i] = PGNO_INVALID;
		if (v[i].dbp->paired_cursor_from_lid(v[i].dbp,
		    lockerid, &dbc, 0) != 0)
			continue;
		if (dbc->dbtype == DB_BTREE) {
			memset(&key, 0, sizeof(key));
			key.data = (void *)v[i].key;
			key.size = v[i].keylen;
			ret = __bam_pfleaf(dbc, &key, &leaf[i]);
		} else
			ret = EINVAL;
		(void)dbc->c_close(dbc);
		if (ret == 0 && leaf[i] == PGNO_INVALID)
			v[i].status = DB_PFLEAF_CACHED;
		else if (ret == DB_FIRST_MISS)
			v[i].status = DB_PFLEAF_INTERIOR;
		else if (ret == DB_LOCK_NOTGRANTED || ret == DB_LOCK_DEADLOCK)
			v[i].status = DB_PFLEAF_LOCKED;
		else if (ret != 0)
			leaf[i] = PGNO_INVALID;
	}

	/* a buffer for each leaf not cached, while no buffer is locked: an
	   allocation may write a dirty page or sleep */
	for (nrd = 0, i = 0; i < n; i++) {
		if (leaf[i] == PGNO_INVALID || v[i].status != DB_PFLEAF_SYNC)
			continue;
		mpf = v[i].dbp->mpf;
		for (j = 0; j < nrd; j++) /* a leaf this batch reads already */
			if (b.dbp[j]->mpf->mfp == mpf->mfp &&
			    b.pgno[j] == leaf[i])
				break;
		if (j < nrd) {
			rd[i] = j;
			continue;
		}
		if ((ret = __memp_aread_alloc(mpf, leaf[i], &bhp)) != 0) {
			if (ret == DB_PAGE_NOTFOUND)
				v[i].status = DB_PFLEAF_FAILED;
			continue;
		}
		if (bhp == NULL) {
			v[i].status = DB_PFLEAF_CACHED;
			continue;
		}
		b.dbp[nrd] = v[i].dbp;
		b.pgno[nrd] = leaf[i];
		b.bhp[nrd] = bhp;
		b.ok[nrd] = PFL_NOTREAD;
		rd[i] = nrd++;
	}

	/* then start them all, and read them at once */
	for (nio = 0, j = 0; j < nrd; j++) {
		mpf = b.dbp[j]->mpf;
		ret = __memp_aread_start(mpf, b.pgno[j], b.bhp[j], &bhp);
		b.bhp[j] = bhp;
		if (ret != 0)
			continue;
		if (bhp == NULL) {
			b.ok[j] = PFL_CACHED;
			continue;
		}
		b.io[nio].fd = mpf->fhp->fd;
		b.io[nio].direct = F_ISSET(mpf->fhp, DB_FH_DIRECT) ? 1 : 0;
		b.io[nio].buf = bhp->buf;
		b.io[nio].len = mpf->mfp->stat.st_pagesize;
		b.io[nio].off = (off_t)b.pgno[j] * mpf->mfp->stat.st_pagesize;
		b.io[nio].res = -EAGAIN;
		b.rd[nio++] = j;
	}
	if (nio > 0 && __os_aio_read(b.io, nio, pfl_done, &b) < 0) {
		/* no backend took them: free the buffers, the caller looks
		   the keys up */
		for (i = 0; i < nio; i++)
			pfl_done(&b, i);
	}
	for (i = 0; i < nio; i++) {
		j = b.rd[i];
		if (b.ok[j] == PFL_NOTREAD)
			continue;
		ATOMIC_ADD64(pfl_stats.submitted, 1);
		if (b.ok[j] == PFL_READ)
			ATOMIC_ADD64(pfl_stats.read, 1);
		else
			ATOMIC_ADD64(pfl_stats.failed, 1);
	}

	for (i = 0; i < n; i++) {
		if (rd[i] >= 0)
			v[i].status = status[b.ok[rd[i]] + 1];
		switch (v[i].status) {
		case DB_PFLEAF_CACHED:
			ATOMIC_ADD64(pfl_stats.cached, 1);
			break;
		case DB_PFLEAF_INTERIOR:
			ATOMIC_ADD64(pfl_stats.interior, 1);
			/* FALLTHROUGH */
		case DB_PFLEAF_SYNC:
			ATOMIC_ADD64(pfl_stats.sync, 1);
			break;
		case DB_PFLEAF_LOCKED:
			ATOMIC_ADD64(pfl_stats.locked, 1);
			break;
		}
	}
	return (0);
}

void
__db_pfleaf_stats(struct db_pfleaf_stats *st)
{
	st->batches = ATOMIC_LOAD64(pfl_stats.batches);
	st->submitted = ATOMIC_LOAD64(pfl_stats.submitted);
	st->read = ATOMIC_LOAD64(pfl_stats.read);
	st->failed = ATOMIC_LOAD64(pfl_stats.failed);
	st->cached = ATOMIC_LOAD64(pfl_stats.cached);
	st->sync = ATOMIC_LOAD64(pfl_stats.sync);
	st->interior = ATOMIC_LOAD64(pfl_stats.interior);
	st->locked = ATOMIC_LOAD64(pfl_stats.locked);
}
