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
 * Batches of page reads for the leaf prefetch (dbinc/pfleaf.h): io_uring or
 * Linux native AIO, by raw system calls, so that neither liburing nor libaio
 * is needed.  Each thread has its own ring or AIO context.  A batch never
 * returns with a read still running: the reads go into buffer pool buffers.
 * Without Linux, there is no backend and every batch is refused.
 */

#include "db_config.h"

#include <sys/types.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "db_int.h"
#include "dbinc/pfleaf.h"

#include "comdb2_atomic.h"
#include "logmsg.h"

uint64_t bb_berkdb_fasttime(void);

static u_int32_t aio_backend; /* DB_PFLEAF_AIO_*, in use by every thread */

const char *
__os_aio_name(int backend)
{
	switch (backend) {
	case DB_PFLEAF_AIO_URING:
		return ("io_uring");
	case DB_PFLEAF_AIO_LINUX:
		return ("aio");
	default:
		return ("off");
	}
}

int
__os_aio_backend(void)
{
	return (ATOMIC_LOAD32(aio_backend));
}

#if defined(__linux__)

#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <linux/aio_abi.h>

/*
 * io_uring, as in the kernel's ABI: linux/io_uring.h is not in every build
 * environment (RHEL 8's kernel headers predate it).  The system call numbers
 * are those of every architecture but alpha, mips and ia64.
 */
#if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#define	OSU_NR_SETUP	__NR_io_uring_setup
#define	OSU_NR_ENTER	__NR_io_uring_enter
#elif defined(__x86_64__) || defined(__aarch64__) || \
    defined(__powerpc64__) || defined(__s390x__)
#define	OSU_NR_SETUP	425
#define	OSU_NR_ENTER	426
#endif

#define	OSU_OP_READV		1	/* IORING_OP_READV (Linux 5.1) */
#define	OSU_ENTER_GETEVENTS	1U	/* IORING_ENTER_GETEVENTS */
#define	OSU_OFF_SQ_RING		0ULL
#define	OSU_OFF_CQ_RING		0x8000000ULL
#define	OSU_OFF_SQES		0x10000000ULL

struct osu_sqring_offsets {
	u_int32_t head, tail, ring_mask, ring_entries, flags, dropped, array;
	u_int32_t resv1;
	u_int64_t resv2;
};

struct osu_cqring_offsets {
	u_int32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags;
	u_int32_t resv1;
	u_int64_t resv2;
};

struct osu_params {
	u_int32_t sq_entries, cq_entries, flags, sq_thread_cpu;
	u_int32_t sq_thread_idle, features, wq_fd, resv[3];
	struct osu_sqring_offsets sq_off;
	struct osu_cqring_offsets cq_off;
};

struct osu_sqe {
	u_int8_t opcode;
	u_int8_t flags;
	u_int16_t ioprio;
	int32_t fd;
	u_int64_t off;
	u_int64_t addr;
	u_int32_t len;
	u_int32_t rw_flags;
	u_int64_t user_data;
	u_int64_t pad[3];
};

struct osu_cqe {
	u_int64_t user_data;
	int32_t res;
	u_int32_t flags;
};

/* the layouts must match the kernel's */
typedef char osu_sqe_size[sizeof(struct osu_sqe) == 64 ? 1 : -1];
typedef char osu_cqe_size[sizeof(struct osu_cqe) == 16 ? 1 : -1];
typedef char osu_params_size[sizeof(struct osu_params) == 120 ? 1 : -1];

/* a thread's ring or AIO context */
struct os_aio_ctx {
	int backend;
	int broken; /* errno of a failure that makes it unusable */

	/* io_uring */
	int fd;
	void *sq_ring, *cq_ring;
	size_t sq_ring_sz, cq_ring_sz, sqes_sz;
	struct osu_sqe *sqes;
	u_int32_t *sq_head, *sq_tail, *sq_mask, *sq_array, sq_entries;
	u_int32_t *cq_head, *cq_tail, *cq_mask;
	struct osu_cqe *cqes;
	struct iovec iov[DB_PFLEAF_MAX];

	/* Linux AIO */
	aio_context_t aio;
	struct iocb cb[DB_PFLEAF_MAX];
	struct iocb *cbp[DB_PFLEAF_MAX];
	struct io_event ev[DB_PFLEAF_MAX];

	/* the batch being read */
	struct __os_aio_io *io;
	void *dst[DB_PFLEAF_MAX]; /* where each read goes */
	char fin[DB_PFLEAF_MAX];  /* its completion was handled */
	u_int64_t start_us;
	void (*done) __P((void *, int));
	void *arg;

	/* aligned buffers for the files opened with O_DIRECT, which the
	   pages are copied from, as __berkdb_pread does */
	void *bounce;
	size_t bounce_sz;
};

static __thread struct os_aio_ctx *aio_ctx;
/* a thread that could not set up a backend tries again only after a while */
#define	OS_AIO_RETRY_SECS	10
static __thread time_t aio_retry_at;

#if defined(OSU_NR_SETUP)
static void
osu_unmap(struct os_aio_ctx *c)
{
	if (c->sqes != NULL)
		(void)munmap(c->sqes, c->sqes_sz);
	if (c->cq_ring != NULL)
		(void)munmap(c->cq_ring, c->cq_ring_sz);
	if (c->sq_ring != NULL)
		(void)munmap(c->sq_ring, c->sq_ring_sz);
	if (c->fd >= 0)
		(void)close(c->fd);
	c->sqes = NULL;
	c->cq_ring = c->sq_ring = NULL;
	c->fd = -1;
}

static void *
osu_map(struct os_aio_ctx *c, size_t sz, u_int64_t off)
{
	void *p;

	p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
	    c->fd, (off_t)off);
	return (p == MAP_FAILED ? NULL : p);
}

/* set up a ring of at least DB_PFLEAF_MAX entries: 0 or an errno */
static int
osu_setup(struct os_aio_ctx *c)
{
	struct osu_params p;
	char *sq, *cq;
	int ret;

	memset(&p, 0, sizeof(p));
	c->fd = (int)syscall(OSU_NR_SETUP, (unsigned)DB_PFLEAF_MAX, &p);
	if (c->fd < 0) {
		ret = errno;
		c->fd = -1;
		return (ret);
	}
	if (p.sq_entries < DB_PFLEAF_MAX) {
		osu_unmap(c);
		return (EINVAL);
	}
	/* the rings are mapped apart: kernels without a single mapping
	   (IORING_FEAT_SINGLE_MMAP) need it, and the others allow it */
	c->sq_ring_sz = p.sq_off.array + p.sq_entries * sizeof(u_int32_t);
	c->cq_ring_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct osu_cqe);
	c->sqes_sz = p.sq_entries * sizeof(struct osu_sqe);
	if ((c->sq_ring = osu_map(c, c->sq_ring_sz, OSU_OFF_SQ_RING)) == NULL ||
	    (c->cq_ring = osu_map(c, c->cq_ring_sz, OSU_OFF_CQ_RING)) == NULL ||
	    (c->sqes = osu_map(c, c->sqes_sz, OSU_OFF_SQES)) == NULL) {
		ret = errno;
		osu_unmap(c);
		return (ret);
	}
	sq = c->sq_ring;
	cq = c->cq_ring;
	c->sq_head = (u_int32_t *)(sq + p.sq_off.head);
	c->sq_tail = (u_int32_t *)(sq + p.sq_off.tail);
	c->sq_mask = (u_int32_t *)(sq + p.sq_off.ring_mask);
	c->sq_array = (u_int32_t *)(sq + p.sq_off.array);
	c->sq_entries = p.sq_entries;
	c->cq_head = (u_int32_t *)(cq + p.cq_off.head);
	c->cq_tail = (u_int32_t *)(cq + p.cq_off.tail);
	c->cq_mask = (u_int32_t *)(cq + p.cq_off.ring_mask);
	c->cqes = (struct osu_cqe *)(cq + p.cq_off.cqes);
	return (0);
}
#endif

/* read i of the batch ended with res: copy it out of its bounce buffer and
   hand it to the caller */
static void
os_aio_end(struct os_aio_ctx *c, int i, long res)
{
	struct __os_aio_io *io;
	int ok;

	if (i < 0 || i >= DB_PFLEAF_MAX || c->fin[i])
		return;
	io = &c->io[i];
	c->fin[i] = 1;
	io->res = res;
	ok = res == (long)io->len;
	if (ok && c->dst[i] != io->buf)
		memcpy(io->buf, c->dst[i], io->len);
	if (res != -EAGAIN) /* a read that was not submitted did no I/O */
		__os_io_read_account(io->len,
		    bb_berkdb_fasttime() - c->start_us, ok);
	c->done(c->arg, i);
}

#if defined(OSU_NR_SETUP)
static void
osu_read(struct os_aio_ctx *c, int n)
{
	struct osu_sqe *sqe;
	struct osu_cqe *cqe;
	u_int32_t head, tail, mask, idx;
	int got[DB_PFLEAF_MAX], i, j, ngot, inflight, consumed, ret, err;
	long res[DB_PFLEAF_MAX];

	/* only this thread writes the submission tail and the completion
	   head; the kernel reads the submission ring only in io_uring_enter,
	   as there is no SQPOLL thread */
	tail = *c->sq_tail;
	mask = *c->sq_mask;
	for (i = 0; i < n; i++) {
		idx = (tail + i) & mask;
		sqe = &c->sqes[idx];
		c->iov[i].iov_base = c->dst[i];
		c->iov[i].iov_len = c->io[i].len;
		memset(sqe, 0, sizeof(*sqe));
		sqe->opcode = OSU_OP_READV;
		sqe->fd = c->io[i].fd;
		sqe->off = (u_int64_t)c->io[i].off;
		sqe->addr = (u_int64_t)(uintptr_t)&c->iov[i];
		sqe->len = 1;
		sqe->user_data = (u_int64_t)i;
		c->sq_array[idx] = idx;
	}
	/* release: the kernel reads the entries once it sees the tail */
	ATOMIC_STORE32_REL(*c->sq_tail, tail + n);

	consumed = err = 0;
	while (consumed < n) {
		ret = (int)syscall(OSU_NR_ENTER, c->fd, (unsigned)(n - consumed),
		    0U, 0U, NULL, (size_t)0);
		if (ret > 0) {
			consumed += ret;
			continue;
		}
		if (ret < 0 && errno == EINTR)
			continue;
		err = ret < 0 ? errno : EAGAIN;
		break;
	}
	if (consumed < n) {
		/* take back the entries the kernel did not consume; a lack of
		   resources is transient, anything else means the ring (or
		   this code) is broken */
		ATOMIC_STORE32_REL(*c->sq_tail, tail + consumed);
		if (err != EAGAIN && err != EBUSY && err != ENOMEM)
			c->broken = err;
		for (i = consumed; i < n; i++)
			os_aio_end(c, i, -EAGAIN);
	}

	for (inflight = consumed; inflight > 0;) {
		ngot = 0;
		head = *c->cq_head;
		/* acquire: the entries up to the tail are written */
		tail = ATOMIC_LOAD32_ACQ(*c->cq_tail);
		while (head != tail) {
			cqe = &c->cqes[head & *c->cq_mask];
			if (cqe->user_data < (u_int64_t)n &&
			    !c->fin[cqe->user_data]) {
				got[ngot] = (int)cqe->user_data;
				res[ngot++] = cqe->res;
			}
			head++;
		}
		ATOMIC_STORE32_REL(*c->cq_head, head);
		for (j = 0; j < ngot; j++) {
			os_aio_end(c, got[j], res[j]);
			inflight--;
		}
		if (inflight == 0 || ngot != 0)
			continue;
		ret = (int)syscall(OSU_NR_ENTER, c->fd, 0U, 1U,
		    OSU_ENTER_GETEVENTS, NULL, (size_t)0);
		if (ret < 0 && errno != EINTR && errno != EAGAIN &&
		    errno != EBUSY) {
			/* the reads still complete into the ring: poll it */
			c->broken = errno;
			(void)usleep(100);
		}
	}
}
#endif

static int
lx_setup(struct os_aio_ctx *c)
{
	c->aio = 0;
	if (syscall(__NR_io_setup, (unsigned)DB_PFLEAF_MAX, &c->aio) != 0) {
		c->aio = 0;
		return (errno);
	}
	return (0);
}

static void
lx_read(struct os_aio_ctx *c, int n)
{
	int i, sub, inflight, ret;

	for (i = 0; i < n; i++) {
		memset(&c->cb[i], 0, sizeof(c->cb[i]));
		c->cb[i].aio_data = (u_int64_t)i;
		c->cb[i].aio_lio_opcode = IOCB_CMD_PREAD;
		c->cb[i].aio_fildes = (u_int32_t)c->io[i].fd;
		c->cb[i].aio_buf = (u_int64_t)(uintptr_t)c->dst[i];
		c->cb[i].aio_nbytes = (u_int64_t)c->io[i].len;
		c->cb[i].aio_offset = (int64_t)c->io[i].off;
		c->cbp[i] = &c->cb[i];
	}

	sub = 0;
	while (sub < n) {
		ret = (int)syscall(__NR_io_submit, c->aio, (long)(n - sub),
		    &c->cbp[sub]);
		if (ret > 0) {
			sub += ret;
			continue;
		}
		if (ret < 0 && errno == EINTR)
			continue;
		break;
	}
	if (sub < n) {
		/* an error of the first iocb not taken (resources, or that
		   iocb itself): the rest is left to normal reads */
		for (i = sub; i < n; i++)
			os_aio_end(c, i, -EAGAIN);
	}

	for (inflight = sub; inflight > 0;) {
		ret = (int)syscall(__NR_io_getevents, c->aio, 1L,
		    (long)inflight, c->ev, NULL);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0) {
			/* io_destroy waits for the reads still running */
			c->broken = errno;
			(void)syscall(__NR_io_destroy, c->aio);
			c->aio = 0;
			for (i = 0; i < sub; i++)
				os_aio_end(c, i, -EIO);
			return;
		}
		for (i = 0; i < ret; i++) {
			if (c->ev[i].data < (u_int64_t)n &&
			    !c->fin[c->ev[i].data]) {
				os_aio_end(c, (int)c->ev[i].data,
				    (long)c->ev[i].res);
				inflight--;
			}
		}
	}
}

static void
os_aio_ctx_free(struct os_aio_ctx *c)
{
	if (c == NULL)
		return;
#if defined(OSU_NR_SETUP)
	if (c->backend == DB_PFLEAF_AIO_URING)
		osu_unmap(c);
#endif
	if (c->backend == DB_PFLEAF_AIO_LINUX && c->aio != 0)
		(void)syscall(__NR_io_destroy, c->aio);
	free(c->bounce);
	free(c);
}

/* the thread's context for backend: NULL if it cannot be set up */
static struct os_aio_ctx *
os_aio_ctx_get(int backend)
{
	static u_int32_t warned;
	struct os_aio_ctx *c;
	int ret;

	if ((c = aio_ctx) != NULL && c->backend == backend)
		return (c);
	os_aio_ctx_free(c);
	aio_ctx = NULL;
	if (aio_retry_at != 0 && time(NULL) < aio_retry_at)
		return (NULL);
	aio_retry_at = 0;
	if ((c = calloc(1, sizeof(*c))) == NULL)
		return (NULL);
	c->backend = backend;
	c->fd = -1;
	switch (backend) {
#if defined(OSU_NR_SETUP)
	case DB_PFLEAF_AIO_URING:
		ret = osu_setup(c);
		break;
#endif
	case DB_PFLEAF_AIO_LINUX:
		ret = lx_setup(c);
		break;
	default:
		ret = EINVAL;
		break;
	}
	if (ret != 0) {
		/* a lack of resources, maybe for a while: keep the backend,
		   this thread's lookups are synchronous until it retries */
		if (!ATOMIC_LOAD32(warned)) {
			XCHANGE32(warned, 1);
			logmsg(LOGMSG_WARN,
			    "osqlpf_async_io: cannot set up %s for a thread: "
			    "%s; its prefetch lookups stay synchronous\n",
			    __os_aio_name(backend), strerror(ret));
		}
		c->backend = DB_PFLEAF_AIO_OFF;
		os_aio_ctx_free(c);
		aio_retry_at = time(NULL) + OS_AIO_RETRY_SECS;
		return (NULL);
	}
	aio_ctx = c;
	return (c);
}

/* point each read at its buffer, or at an aligned bounce buffer for a file
   opened with O_DIRECT: 0, or ENOMEM */
static int
os_aio_targets(struct os_aio_ctx *c, struct __os_aio_io *io, int n)
{
	size_t need, at;
	void *p;
	int i;

	for (need = 0, i = 0; i < n; i++)
		if (io[i].direct)
			need += (io[i].len + 4095) & ~(size_t)4095;
	if (need > c->bounce_sz) {
		if (posix_memalign(&p, 4096, need) != 0)
			return (ENOMEM);
		free(c->bounce);
		c->bounce = p;
		c->bounce_sz = need;
	}
	for (at = 0, i = 0; i < n; i++) {
		if (io[i].direct) {
			c->dst[i] = (char *)c->bounce + at;
			at += (io[i].len + 4095) & ~(size_t)4095;
		} else
			c->dst[i] = io[i].buf;
	}
	return (0);
}

/*
 * __os_aio_read --
 *	Read the n pages of io at once with the backend in use.  done(arg, i)
 *	is called once for each read as it ends, with io[i].res set (a read
 *	not submitted gets -EAGAIN); all have ended when this returns n.  -1:
 *	no backend could take the batch, nothing was read and done is not
 *	called.
 */
int
__os_aio_read(struct __os_aio_io *io, int n, void (*done)(void *, int),
    void *arg)
{
	struct os_aio_ctx *c;
	u_int32_t backend;
	int broken;

	backend = ATOMIC_LOAD32(aio_backend);
	if (backend == DB_PFLEAF_AIO_OFF) {
		/* free a context of a backend no longer used */
		os_aio_ctx_free(aio_ctx);
		aio_ctx = NULL;
		return (-1);
	}
	if (n <= 0 || n > DB_PFLEAF_MAX ||
	    (c = os_aio_ctx_get(backend)) == NULL ||
	    os_aio_targets(c, io, n) != 0)
		return (-1);
	c->io = io;
	c->done = done;
	c->arg = arg;
	memset(c->fin, 0, sizeof(c->fin));
	c->start_us = bb_berkdb_fasttime();
	switch (backend) {
#if defined(OSU_NR_SETUP)
	case DB_PFLEAF_AIO_URING:
		osu_read(c, n);
		break;
#endif
	default:
		lx_read(c, n);
		break;
	}
	c->io = NULL;
	if ((broken = c->broken) != 0) {
		/* turn the backend off, unless it was changed meanwhile */
		os_aio_ctx_free(c);
		aio_ctx = NULL;
		if (CAS32(aio_backend, backend, DB_PFLEAF_AIO_OFF))
			logmsg(LOGMSG_ERROR,
			    "osqlpf_async_io: %s failed: %s; prefetch "
			    "lookups go synchronous\n",
			    __os_aio_name(backend), strerror(broken));
	}
	return (n);
}

void
__os_aio_thread_end(void)
{
	os_aio_ctx_free(aio_ctx);
	aio_ctx = NULL;
}

/* the value of a line of /etc/os-release, without quotes */
static void
osr_value(const char *s, char *out, size_t sz)
{
	size_t n;

	if (*s == '"' || *s == '\'')
		s++;
	for (n = 0; n + 1 < sz && s[n] != '\0' && s[n] != '"' &&
	    s[n] != '\'' && s[n] != '\n'; n++)
		out[n] = s[n];
	out[n] = '\0';
}

/* io_uring is used only on RHEL 9 or newer, or a distribution built from
   it (ID_LIKE has rhel): 1 if so, else 0 with the reason in why */
static int
osr_rhel9(char *why, size_t sz)
{
	char line[256], id[64], like[192], ver[64], *tok, *save;
	FILE *f;
	int rhel;

	id[0] = like[0] = ver[0] = '\0';
	if ((f = fopen("/etc/os-release", "r")) == NULL) {
		snprintf(why, sz, "cannot read /etc/os-release: %s",
		    strerror(errno));
		return (0);
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "ID=", 3) == 0)
			osr_value(line + 3, id, sizeof(id));
		else if (strncmp(line, "ID_LIKE=", 8) == 0)
			osr_value(line + 8, like, sizeof(like));
		else if (strncmp(line, "VERSION_ID=", 11) == 0)
			osr_value(line + 11, ver, sizeof(ver));
	}
	(void)fclose(f);
	rhel = strcmp(id, "rhel") == 0;
	for (tok = strtok_r(like, " ", &save); tok != NULL && !rhel;
	    tok = strtok_r(NULL, " ", &save))
		rhel = strcmp(tok, "rhel") == 0;
	if (!rhel) {
		snprintf(why, sz, "not RHEL (ID=%s)", id);
		return (0);
	}
	if (atoi(ver) < 9) {
		snprintf(why, sz, "RHEL %s, older than 9", ver);
		return (0);
	}
	return (1);
}

/* can the backend be used here: 1 if so, else 0 with the reason in why */
static int
os_aio_usable(int backend, char *why, size_t sz)
{
	aio_context_t ctx;
#if defined(OSU_NR_SETUP)
	struct osu_params p;
	int fd;
#endif

	switch (backend) {
	case DB_PFLEAF_AIO_URING:
#if defined(OSU_NR_SETUP)
		if (!osr_rhel9(why, sz))
			return (0);
		/* ENOSYS before Linux 5.1 (RHEL 8), EPERM when
		   kernel.io_uring_disabled forbids it */
		memset(&p, 0, sizeof(p));
		if ((fd = (int)syscall(OSU_NR_SETUP, 1U, &p)) < 0) {
			snprintf(why, sz, "io_uring_setup: %s",
			    strerror(errno));
			return (0);
		}
		(void)close(fd);
		return (1);
#else
		snprintf(why, sz, "no io_uring system call number for this "
		    "architecture");
		return (0);
#endif
	case DB_PFLEAF_AIO_LINUX:
		ctx = 0;
		if (syscall(__NR_io_setup, 1U, &ctx) != 0) {
			snprintf(why, sz, "io_setup: %s", strerror(errno));
			return (0);
		}
		(void)syscall(__NR_io_destroy, ctx);
		return (1);
	default:
		snprintf(why, sz, "unknown backend %d", backend);
		return (0);
	}
}

#else /* !__linux__ */

int
__os_aio_read(struct __os_aio_io *io, int n, void (*done)(void *, int),
    void *arg)
{
	COMPQUIET(io, NULL);
	COMPQUIET(n, 0);
	COMPQUIET(done, NULL);
	COMPQUIET(arg, NULL);
	return (-1);
}

void
__os_aio_thread_end(void)
{
}

static int
os_aio_usable(int backend, char *why, size_t sz)
{
	COMPQUIET(backend, 0);
	snprintf(why, sz, "not Linux");
	return (0);
}

#endif /* __linux__ */

/*
 * __os_aio_set --
 *	Use backend for the batches of prefetch reads, if it works here, else
 *	none (each prefetch lookup reads its pages itself, as without
 *	batches).  Returns the backend now in use.
 */
int
__os_aio_set(int backend)
{
	char why[160];
	int use;

	use = DB_PFLEAF_AIO_OFF;
	if (backend != DB_PFLEAF_AIO_OFF) {
		if (os_aio_usable(backend, why, sizeof(why)))
			use = backend;
		else
			logmsg(LOGMSG_WARN,
			    "osqlpf_async_io %s is not available: %s; "
			    "prefetch lookups stay synchronous\n",
			    __os_aio_name(backend), why);
	}
	XCHANGE32(aio_backend, use);
	if (use != DB_PFLEAF_AIO_OFF)
		logmsg(LOGMSG_USER,
		    "osqlpf_async_io: prefetch reads use %s\n",
		    __os_aio_name(use));
	return (use);
}
