/*-------------------------------------------------------------------------
 *
 * pgb_shmem.c
 *    Fixed shared memory management, backend-local epoch-driven snapshot
 *    refresh, and atomic CRC32C file persistence ($PGDATA/pg_stat/pgbreaker.rules).
 *
 * Zero Background Worker, zero SPI, works identically on primary and
 * read-only hot standby nodes, decouples in-memory rule publication from
 * disk durability, and Fail-Opens on missing, unreadable, or corrupt files.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_pg.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/file_perm.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/shmem.h"
#include "utils/memutils.h"

/* Global shared memory pointers (initialized during shmem_startup_hook). */
PgbShmemHeader *pgb_shmem = NULL;
PgbRuleSlot    *pgb_slots = NULL;

/* Chained shared memory hooks. */
#if PGB_HAS_SHMEM_REQUEST_HOOK
static shmem_request_hook_type prev_shmem_request_hook = NULL;
#endif
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;

/* Backend-local read-only snapshot (allocated once in TopMemoryContext). */
static PgbLocalSnapshot pgb_snapshot;
static void            *pgb_snapshot_buf = NULL;
static bool             pgb_snapshot_ready = false;

/* Per-backend sequence for O_EXCL temporary persistence filenames. */
static uint64_t         pgb_tmp_seq = 0ULL;

static void pgb_shmem_request(void);
static void pgb_shmem_startup(void);
static pg_crc32c pgb_compute_persist_crc(const PgbPersistHeader *hdr,
										 const PgbPersistRule *rules,
										 uint32_t rule_count);
static bool pgb_write_all(int fd, const void *buf, size_t len);
static bool pgb_read_all(int fd, void *buf, size_t len);
static uint32_t pgb_collect_persist_rules_locked(PgbPersistRule *out_rules,
												 uint32_t *out_next_rule_id);
static bool pgb_persist_save_rules(const PgbPersistRule *rules,
								   uint32_t rule_count,
								   uint32_t next_rule_id);
static bool pgb_persist_rule_valid(const PgbPersistRule *rec);
static int pgb_rule_key_cmp_val(PgbRuleKey a, PgbRuleKey b);
static void pgb_heapsort_u32(uint32_t *arr, uint32_t n);
static void pgb_heapsort_rule_keys(PgbRuleKey *arr, uint32_t n);
static bool pgb_u32_sorted_contains(const uint32_t *sorted,
									uint32_t n,
									uint32_t val);
static bool pgb_is_orphan_tmp_name(const char *name);
static void pgb_cleanup_orphan_tmp_files(void);
static void pgb_reset_all_slots_locked(void);
static void pgb_persist_load_locked(void);

/*
 * Exact shared memory footprint for header + max_rules cacheline-aligned slots.
 */
Size
pgb_shmem_size(int max_rules)
{
	Size size;

	size = CACHELINEALIGN(sizeof(PgbShmemHeader));
	size = add_size(size, mul_size((Size) max_rules, sizeof(PgbRuleSlot)));
	return size;
}

static void
pgb_shmem_request(void)
{
#if PGB_HAS_SHMEM_REQUEST_HOOK
	if (prev_shmem_request_hook)
		prev_shmem_request_hook();
#endif

	RequestAddinShmemSpace(pgb_shmem_size(pgb_max_rules));
	RequestNamedLWLockTranche(PGB_TRANCHE_NAME, PGB_NUM_LWLOCKS);
}

/*
 * Install shared memory request and startup hooks (PG 14 - 18 compatible).
 */
void
pgb_shmem_install_hooks(void)
{
#if PGB_HAS_SHMEM_REQUEST_HOOK
	prev_shmem_request_hook = shmem_request_hook;
	shmem_request_hook = pgb_shmem_request;
#else
	pgb_shmem_request();
#endif

	prev_shmem_startup_hook = shmem_startup_hook;
	shmem_startup_hook = pgb_shmem_startup;
}

static void
pgb_reset_all_slots_locked(void)
{
	uint32_t i;

	for (i = 0; i < pgb_shmem->max_rules; i++)
		pgb_slot_init(&pgb_slots[i]);

	pgb_shmem->next_rule_id = 1u;
	pgb_shmem->persist_truncated = false;
	pgb_shmem->persist_save_pending = false;
	pgb_atomic_store_release_u32(&pgb_shmem->rule_count, 0u);
	pgb_atomic_store_release_u64(&pgb_shmem->rule_epoch, 1ULL);
	pgb_atomic_store_release_u64(&pgb_shmem->persisted_epoch, 1ULL);
}

static bool
pgb_is_orphan_tmp_name(const char *name)
{
	static const char prefix[] = "pgbreaker.rules.tmp.";
	const size_t      prefix_len = sizeof(prefix) - 1u;
	const char       *p;
	size_t            digits;

	if (strncmp(name, prefix, prefix_len) != 0)
		return false;

	p = name + prefix_len;
	digits = 0u;
	while (*p >= '0' && *p <= '9')
	{
		digits++;
		p++;
	}
	if (digits == 0u || *p != '.')
		return false;

	p++;
	digits = 0u;
	while (*p >= '0' && *p <= '9')
	{
		digits++;
		p++;
	}
	return digits > 0u && *p == '\0';
}

/*
 * Remove leftover temporary files from interrupted persistence saves on
 * startup. Strictly ignores non-regular entries and symlinks (Fail-Open).
 */
static void
pgb_cleanup_orphan_tmp_files(void)
{
	DIR           *dir;
	struct dirent *de;

	dir = opendir(PGSTAT_STAT_PERMANENT_DIRECTORY);
	if (dir == NULL)
		return;

	while ((de = readdir(dir)) != NULL)
	{
		char        fullpath[MAXPGPATH];
		struct stat st;
		int         len;

		if (!pgb_is_orphan_tmp_name(de->d_name))
			continue;

		len = snprintf(fullpath, sizeof(fullpath), "%s/%s",
					   PGSTAT_STAT_PERMANENT_DIRECTORY, de->d_name);
		if (len < 0 || (size_t) len >= sizeof(fullpath))
			continue;

		if (lstat(fullpath, &st) == 0 && S_ISREG(st.st_mode))
			(void) unlink(fullpath);
	}

	(void) closedir(dir);
}

static void
pgb_shmem_startup(void)
{
	bool found;

	if (prev_shmem_startup_hook)
		prev_shmem_startup_hook();

	pgb_shmem = NULL;
	pgb_slots = NULL;

	LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

	pgb_shmem = (PgbShmemHeader *) ShmemInitStruct(PGB_SHMEM_NAME,
												   pgb_shmem_size(pgb_max_rules),
												   &found);
	pgb_slots = (PgbRuleSlot *) ((char *) pgb_shmem +
								 CACHELINEALIGN(sizeof(PgbShmemHeader)));

	if (!found)
	{
		LWLockPadded *locks;

		memset(pgb_shmem, 0, CACHELINEALIGN(sizeof(PgbShmemHeader)));
		locks = GetNamedLWLockTranche(PGB_TRANCHE_NAME);

		pgb_shmem->lock = &locks[0].lock;
		pgb_shmem->persist_lock = &locks[1].lock;
		pgb_shmem->max_rules = (uint32_t) pgb_max_rules;
		pgb_shmem->next_rule_id = 1u;
		pgb_shmem->persist_truncated = false;
		pgb_shmem->persist_save_pending = false;
		pgb_shmem->persist_parent_sync_pending = false;

		pgb_atomic_init_u64(&pgb_shmem->rule_epoch, 1ULL);
		pgb_atomic_init_u64(&pgb_shmem->persisted_epoch, 1ULL);
		pgb_atomic_init_u32(&pgb_shmem->rule_count, 0u);
		pgb_atomic_init_u64(&pgb_shmem->log_window_state, 0ULL);

		pgb_reset_all_slots_locked();

		/* Clean up interrupted temp files before loading persisted rules. */
		pgb_cleanup_orphan_tmp_files();

		/* Fail-Open startup load from $PGDATA/pg_stat/pgbreaker.rules. */
		pgb_persist_load_locked();
	}

	LWLockRelease(AddinShmemInitLock);
}

/*
 * Return the backend-local read-only snapshot, refreshing lazily ONLY when
 * rule_epoch changes (or when force_refresh is requested after a stale-gen
 * race). Warm steady-state hot path acquires ZERO LWLocks and does ZERO
 * memory allocations.
 */
PgbLocalSnapshot *
pgb_snapshot_get(bool force_refresh)
{
	uint64_t cur_epoch;
	bool     rebuilt;

	if (pgb_shmem == NULL || pgb_slots == NULL)
		return NULL;

	cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);

	if (!force_refresh && pgb_snapshot_ready &&
		pgb_snapshot.cached_epoch == cur_epoch)
		return &pgb_snapshot;

	if (!pgb_snapshot_ready)
	{
		size_t req_bytes;

		req_bytes = pgb_snapshot_required_bytes(pgb_shmem->max_rules);
		if (req_bytes == 0)
			return NULL;

		pgb_snapshot_buf = MemoryContextAlloc(TopMemoryContext, req_bytes);
		if (!pgb_snapshot_init(&pgb_snapshot,
							   pgb_snapshot_buf,
							   req_bytes,
							   pgb_shmem->max_rules))
		{
			pfree(pgb_snapshot_buf);
			pgb_snapshot_buf = NULL;
			return NULL;
		}
		pgb_snapshot_ready = true;
	}

	LWLockAcquire(pgb_shmem->lock, LW_SHARED);
	cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
	rebuilt = pgb_snapshot_rebuild(&pgb_snapshot,
								   pgb_slots,
								   pgb_shmem->max_rules,
								   cur_epoch);
	LWLockRelease(pgb_shmem->lock);

	if (!rebuilt)
		return NULL;

	return &pgb_snapshot;
}

/*
 * Copy all active rules into caller-provided `out_rules` (length >= max_rules).
 * Caller must hold pgb_shmem->lock (LW_SHARED or LW_EXCLUSIVE).
 */
static uint32_t
pgb_collect_persist_rules_locked(PgbPersistRule *out_rules,
								 uint32_t *out_next_rule_id)
{
	uint32_t i;
	uint32_t count = 0;

	for (i = 0; i < pgb_shmem->max_rules; i++)
	{
		const PgbRuleSlot *slot = &pgb_slots[i];

		if (!slot->in_use)
			continue;

		memset(&out_rules[count], 0, sizeof(PgbPersistRule));
		out_rules[count].rule_id = slot->rule_id;
		out_rules[count].max_concurrency = slot->max_concurrency;
		out_rules[count].max_qps = slot->max_qps;
		out_rules[count].burst = slot->burst;
		out_rules[count].query_id = slot->key.query_id;
		out_rules[count].db_oid = slot->key.db_oid;
		out_rules[count].role_oid = slot->key.role_oid;
		out_rules[count].shadow = slot->shadow ? 1u : 0u;
		count++;
	}

	if (out_next_rule_id != NULL)
		*out_next_rule_id = pgb_shmem->next_rule_id;

	return count;
}

static pg_crc32c
pgb_compute_persist_crc(const PgbPersistHeader *hdr,
						const PgbPersistRule *rules,
						uint32_t rule_count)
{
	PgbPersistHeader tmp;
	pg_crc32c        crc;

	tmp = *hdr;
	tmp.crc = 0;

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, &tmp, sizeof(tmp));
	if (rule_count > 0 && rules != NULL)
		COMP_CRC32C(crc, rules, (size_t) rule_count * sizeof(PgbPersistRule));
	FIN_CRC32C(crc);
	return crc;
}

static bool
pgb_write_all(int fd, const void *buf, size_t len)
{
	const char *p = (const char *) buf;
	size_t      remaining = len;

	while (remaining > 0)
	{
		ssize_t n;

		n = write(fd, p, remaining);
		if (n < 0)
		{
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
		{
			errno = EIO;
			return false;
		}
		p += n;
		remaining -= (size_t) n;
	}
	return true;
}

static bool
pgb_read_all(int fd, void *buf, size_t len)
{
	char  *p = (char *) buf;
	size_t remaining = len;

	while (remaining > 0)
	{
		ssize_t n;

		n = read(fd, p, remaining);
		if (n < 0)
		{
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;  /* unexpected EOF */
		p += n;
		remaining -= (size_t) n;
	}
	return true;
}

/*
 * Atomically persist the rule table to $PGDATA/pg_stat/pgbreaker.rules via
 * unique O_EXCL temp file -> pg_fsync -> direct rename -> directory fsync.
 *
 * Avoids durable_rename() because durable_rename() opens any pre-existing
 * destination O_RDWR (following symlinks and failing EINVAL on a FIFO).
 * Caller must hold persist_lock. Returns true iff persistence succeeded under
 * PostgreSQL's configured durability policy (honoring fsync).
 */
static bool
pgb_persist_save_rules(const PgbPersistRule *rules,
					   uint32_t rule_count,
					   uint32_t next_rule_id)
{
	PgbPersistHeader hdr;
	char             tmp_path[MAXPGPATH];
	int              open_flags;
	int              fd = -1;
	int              save_errno = 0;
	int              attempt;

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = PGB_PERSIST_MAGIC;
	hdr.version = PGB_PERSIST_VERSION;
	hdr.rule_count = rule_count;
	hdr.next_rule_id = next_rule_id;
	hdr.crc = pgb_compute_persist_crc(&hdr, rules, rule_count);

	open_flags = O_WRONLY | O_CREAT | O_EXCL | PG_BINARY;
#ifdef O_NOFOLLOW
	open_flags |= O_NOFOLLOW;
#endif

	for (attempt = 0; attempt < 16; attempt++)
	{
		pgb_tmp_seq++;
		snprintf(tmp_path, sizeof(tmp_path), "%s.%d.%llu",
				 PGB_PERSIST_TMP_REL_PATH,
				 (int) MyProcPid,
				 (unsigned long long) pgb_tmp_seq);

		fd = BasicOpenFilePerm(tmp_path, open_flags, pg_file_create_mode);
		if (fd >= 0)
			break;

		if (errno == ENOENT)
		{
			/* Ensure pg_stat directory exists and remember parent fsync duty. */
			if (MakePGDirectory(PGSTAT_STAT_PERMANENT_DIRECTORY) == 0)
				pgb_shmem->persist_parent_sync_pending = true;
			fd = BasicOpenFilePerm(tmp_path, open_flags, pg_file_create_mode);
			if (fd >= 0)
				break;
		}

		if (errno != EEXIST)
			break;
	}

	if (fd < 0)
	{
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not create temporary rules file \"%s\": %m",
						tmp_path)));
		return false;
	}

	if (!pgb_write_all(fd, &hdr, sizeof(hdr)) ||
		(rule_count > 0 &&
		 !pgb_write_all(fd, rules, (size_t) rule_count * sizeof(PgbPersistRule))))
	{
		save_errno = errno;
		close(fd);
		(void) unlink(tmp_path);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not write temporary rules file \"%s\": %m",
						tmp_path)));
		return false;
	}

	if (pg_fsync(fd) != 0)
	{
		save_errno = errno;
		close(fd);
		(void) unlink(tmp_path);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not fsync temporary rules file \"%s\": %m",
						tmp_path)));
		return false;
	}

	if (close(fd) != 0)
	{
		save_errno = errno;
		(void) unlink(tmp_path);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not close temporary rules file \"%s\": %m",
						tmp_path)));
		return false;
	}

	if (rename(tmp_path, PGB_PERSIST_REL_PATH) != 0)
	{
		save_errno = errno;
		(void) unlink(tmp_path);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not rename temporary rules file \"%s\" to \"%s\": %m",
						tmp_path, PGB_PERSIST_REL_PATH)));
		return false;
	}

	if (fsync_fname_ext(PGSTAT_STAT_PERMANENT_DIRECTORY, true, false, WARNING) != 0)
		return false;

	if (pgb_shmem->persist_parent_sync_pending)
	{
		if (fsync_fname_ext(".", true, false, WARNING) != 0)
			return false;
		pgb_shmem->persist_parent_sync_pending = false;
	}

	return true;
}

/*
 * Flush latest rule table to disk through at least `target_epoch`.
 *
 * Called AFTER releasing pgb_shmem->lock so emergency in-memory mutations
 * publish immediately even if disk I/O is slow or stalled. Waiters for
 * persist_lock remain interruptible via CHECK_FOR_INTERRUPTS() and exit early
 * if another writer already persisted through `target_epoch`. Performs at most
 * one snapshot+save pass while holding persist_lock so ownership is strictly
 * bounded under continuous mutation streams.
 */
void
pgb_persist_flush(uint64_t target_epoch)
{
	PgbPersistRule *persist_buf;
	bool            truncated = false;
	bool            do_save = false;
	uint64_t        cur_epoch = 0ULL;
	uint64_t        pers_epoch = 0ULL;
	uint32_t        max_rules = 0u;
	uint32_t        persist_count = 0u;
	uint32_t        persist_next_id = 1u;

	if (pgb_shmem == NULL || pgb_slots == NULL)
		return;

	if (pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch) >= target_epoch)
		return;

	/* Allocate staging buffer before acquiring persist_lock. */
	persist_buf = (PgbPersistRule *) palloc_extended(
		sizeof(PgbPersistRule) * (size_t) pgb_shmem->max_rules,
		MCXT_ALLOC_NO_OOM);
	if (persist_buf == NULL)
	{
		ereport(WARNING,
				(errmsg("pgbreaker: out of memory preparing rules persistence snapshot; in-memory rules remain active")));
		return;
	}

	while (!LWLockConditionalAcquire(pgb_shmem->persist_lock, LW_EXCLUSIVE))
	{
		if (pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch) >= target_epoch)
		{
			pfree(persist_buf);
			return;
		}
		CHECK_FOR_INTERRUPTS();
		pg_usleep(1000L);
	}

	LWLockAcquire(pgb_shmem->lock, LW_SHARED);
	truncated = pgb_shmem->persist_truncated;
	cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
	pers_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch);
	max_rules = pgb_shmem->max_rules;

	if (!truncated && pers_epoch < target_epoch)
	{
		persist_count = pgb_collect_persist_rules_locked(persist_buf,
														 &persist_next_id);
		do_save = true;
	}
	LWLockRelease(pgb_shmem->lock);

	if (truncated)
	{
		ereport(WARNING,
				(errmsg("pgbreaker: rule persistence is paused to preserve oversized startup rules file (pgbreaker.max_rules=%u); run pgbreaker.clear_rules() to resume persistence",
						max_rules)));
	}
	else if (do_save)
	{
		if (pgb_persist_save_rules(persist_buf, persist_count, persist_next_id))
		{
			LWLockAcquire(pgb_shmem->lock, LW_EXCLUSIVE);
			pgb_atomic_store_release_u64(&pgb_shmem->persisted_epoch, cur_epoch);
			if (pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch) == cur_epoch)
				pgb_shmem->persist_save_pending = false;
			LWLockRelease(pgb_shmem->lock);
		}
	}

	LWLockRelease(pgb_shmem->persist_lock);
	pfree(persist_buf);
}

static bool
pgb_persist_rule_valid(const PgbPersistRule *rec)
{
	if (rec->rule_id == 0u || rec->rule_id > (uint32_t) INT32_MAX)
		return false;
	if (rec->max_concurrency < PGB_UNLIMITED)
		return false;
	if (rec->max_qps < PGB_UNLIMITED || rec->max_qps == 0 ||
		rec->max_qps > PGB_GCRA_MAX_QPS)
		return false;
	if (rec->burst < 0)
		return false;
	if (rec->shadow > 1u)
		return false;
	return true;
}

static int
pgb_rule_key_cmp_val(PgbRuleKey a, PgbRuleKey b)
{
	if (a.query_id < b.query_id)
		return -1;
	if (a.query_id > b.query_id)
		return 1;
	if (a.db_oid < b.db_oid)
		return -1;
	if (a.db_oid > b.db_oid)
		return 1;
	if (a.role_oid < b.role_oid)
		return -1;
	if (a.role_oid > b.role_oid)
		return 1;
	return 0;
}

/*
 * Iterative in-place heapsort (true worst-case O(N log N), zero recursion)
 * used on startup validation arrays to avoid adversarial quadratic pivots.
 */
static void
pgb_heapsort_u32(uint32_t *arr, uint32_t n)
{
	uint32_t start;
	uint32_t end;

	if (n < 2u)
		return;

	start = n / 2u;
	end = n;

	while (end > 1u)
	{
		uint32_t root;

		if (start > 0u)
		{
			start--;
		}
		else
		{
			uint32_t tmp;

			end--;
			tmp = arr[end];
			arr[end] = arr[0];
			arr[0] = tmp;
		}

		root = start;
		while (2u * root + 1u < end)
		{
			uint32_t child = 2u * root + 1u;
			uint32_t tmp;

			if (child + 1u < end && arr[child] < arr[child + 1u])
				child++;
			if (arr[root] >= arr[child])
				break;

			tmp = arr[root];
			arr[root] = arr[child];
			arr[child] = tmp;
			root = child;
		}
	}
}

static void
pgb_heapsort_rule_keys(PgbRuleKey *arr, uint32_t n)
{
	uint32_t start;
	uint32_t end;

	if (n < 2u)
		return;

	start = n / 2u;
	end = n;

	while (end > 1u)
	{
		uint32_t root;

		if (start > 0u)
		{
			start--;
		}
		else
		{
			PgbRuleKey tmp;

			end--;
			tmp = arr[end];
			arr[end] = arr[0];
			arr[0] = tmp;
		}

		root = start;
		while (2u * root + 1u < end)
		{
			uint32_t   child = 2u * root + 1u;
			PgbRuleKey tmp;

			if (child + 1u < end &&
				pgb_rule_key_cmp_val(arr[child], arr[child + 1u]) < 0)
				child++;
			if (pgb_rule_key_cmp_val(arr[root], arr[child]) >= 0)
				break;

			tmp = arr[root];
			arr[root] = arr[child];
			arr[child] = tmp;
			root = child;
		}
	}
}

static bool
pgb_u32_sorted_contains(const uint32_t *sorted, uint32_t n, uint32_t val)
{
	uint32_t lo = 0u;
	uint32_t hi = n;

	while (lo < hi)
	{
		uint32_t mid = lo + (hi - lo) / 2u;

		if (sorted[mid] == val)
			return true;
		if (sorted[mid] < val)
			lo = mid + 1u;
		else
			hi = mid;
	}
	return false;
}

/*
 * Fail-Open loader called once during shmem_startup_hook.
 * Missing, non-regular, unreadable, or corrupt persistence files NEVER block
 * PostgreSQL startup.
 */
static void
pgb_persist_load_locked(void)
{
	int               open_flags;
	int               fd;
	struct stat       st;
	PgbPersistHeader  hdr;
	PgbPersistRule   *records = NULL;
	uint32_t         *ids = NULL;
	PgbRuleKey       *keys = NULL;
	pg_crc32c         computed_crc;
	uint64_t          expected_size;
	uint32_t          load_count;
	bool              saw_oversize = false;
	bool              inconclusive_oversize = false;
	bool              truncated = false;
	uint32_t          max_id = 0u;
	uint32_t          next_id;
	uint32_t          i;
	const char       *reason = NULL;

	open_flags = O_RDONLY | PG_BINARY;
#ifdef O_NONBLOCK
	open_flags |= O_NONBLOCK;
#endif
#ifdef O_NOFOLLOW
	open_flags |= O_NOFOLLOW;
#endif

	fd = BasicOpenFile(PGB_PERSIST_REL_PATH, open_flags);
	if (fd < 0)
	{
		if (errno == ENOENT)
			return;  /* Normal clean startup with no persisted rules yet. */

		pgb_atomic_store_release_u64(&pgb_shmem->persisted_epoch, 0ULL);
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not open rules file \"%s\": %m; starting with zero rules",
						PGB_PERSIST_REL_PATH)));
		return;
	}

	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
	{
		reason = "not a regular file";
		goto fail_open;
	}

	if ((uint64_t) st.st_size < (uint64_t) sizeof(PgbPersistHeader))
	{
		reason = "truncated header";
		goto fail_open;
	}

	if (!pgb_read_all(fd, &hdr, sizeof(hdr)))
	{
		reason = "short header read";
		goto fail_open;
	}

	if (hdr.magic != PGB_PERSIST_MAGIC)
	{
		reason = "invalid magic number";
		goto fail_open;
	}

	if (hdr.version != PGB_PERSIST_VERSION)
	{
		reason = "unsupported format version";
		goto fail_open;
	}

	if (hdr.rule_count > PGB_MAX_RULES_LIMIT)
	{
		reason = "rule count exceeds maximum limit";
		goto fail_open;
	}

	expected_size = (uint64_t) sizeof(PgbPersistHeader) +
		((uint64_t) hdr.rule_count * (uint64_t) sizeof(PgbPersistRule));
	if ((uint64_t) st.st_size != expected_size)
	{
		reason = "file size mismatch";
		goto fail_open;
	}

	if (hdr.rule_count > pgb_shmem->max_rules)
		saw_oversize = true;

	if (hdr.rule_count > 0)
	{
		size_t bytes;

		bytes = (size_t) hdr.rule_count * sizeof(PgbPersistRule);
		records = (PgbPersistRule *) palloc_extended(bytes, MCXT_ALLOC_NO_OOM);
		if (records == NULL)
		{
			inconclusive_oversize = saw_oversize;
			reason = "out of memory allocating load buffer";
			goto fail_open;
		}

		if (!pgb_read_all(fd, records, bytes))
		{
			inconclusive_oversize = saw_oversize;
			reason = "short rule payload read";
			goto fail_open;
		}
	}

	computed_crc = pgb_compute_persist_crc(&hdr, records, hdr.rule_count);
	if (!EQ_CRC32C(computed_crc, hdr.crc))
	{
		reason = "CRC32C checksum mismatch";
		goto fail_open;
	}

	/* Validate bounds for every record before populating shared memory. */
	for (i = 0; i < hdr.rule_count; i++)
	{
		if (!pgb_persist_rule_valid(&records[i]))
		{
			reason = "invalid rule field bounds";
			goto fail_open;
		}
	}

	/*
	 * Worst-case O(N log N) duplicate rule_id and PgbRuleKey verification.
	 * Keep sorted `ids[]` for hdr.rule_count > 0 so next_rule_id validation
	 * can check occupancy in O(log N) even after ID wraparound.
	 */
	if (hdr.rule_count > 0)
	{
		ids = (uint32_t *) palloc_extended(
			sizeof(uint32_t) * (size_t) hdr.rule_count,
			MCXT_ALLOC_NO_OOM);
		if (ids == NULL)
		{
			inconclusive_oversize = saw_oversize;
			reason = "out of memory validating persisted rule IDs";
			goto fail_open;
		}

		for (i = 0; i < hdr.rule_count; i++)
			ids[i] = records[i].rule_id;

		pgb_heapsort_u32(ids, hdr.rule_count);
		for (i = 1; i < hdr.rule_count; i++)
		{
			if (ids[i] == ids[i - 1])
			{
				reason = "duplicate rule_id";
				goto fail_open;
			}
		}

		if (hdr.rule_count > 1)
		{
			keys = (PgbRuleKey *) palloc_extended(
				sizeof(PgbRuleKey) * (size_t) hdr.rule_count,
				MCXT_ALLOC_NO_OOM);
			if (keys == NULL)
			{
				inconclusive_oversize = saw_oversize;
				reason = "out of memory validating persisted rule keys";
				goto fail_open;
			}

			for (i = 0; i < hdr.rule_count; i++)
			{
				keys[i].query_id = records[i].query_id;
				keys[i].db_oid = records[i].db_oid;
				keys[i].role_oid = records[i].role_oid;
			}

			pgb_heapsort_rule_keys(keys, hdr.rule_count);
			for (i = 1; i < hdr.rule_count; i++)
			{
				if (pgb_key_equal(keys[i], keys[i - 1]))
				{
					reason = "duplicate rule key";
					goto fail_open;
				}
			}
		}
	}

	load_count = hdr.rule_count;
	if (load_count > pgb_shmem->max_rules)
	{
		ereport(WARNING,
				(errmsg("pgbreaker: rules file \"%s\" contains %u rules, exceeding pgbreaker.max_rules=%u; loading first %u rules and pausing persistence until pgbreaker.clear_rules()",
						PGB_PERSIST_REL_PATH,
						hdr.rule_count,
						pgb_shmem->max_rules,
						pgb_shmem->max_rules)));
		load_count = pgb_shmem->max_rules;
		truncated = true;
	}

	for (i = 0; i < load_count; i++)
	{
		PgbRuleSlot          *slot = &pgb_slots[i];
		const PgbPersistRule *rec = &records[i];

		slot->rule_id = rec->rule_id;
		slot->key.query_id = rec->query_id;
		slot->key.db_oid = rec->db_oid;
		slot->key.role_oid = rec->role_oid;
		slot->max_concurrency = rec->max_concurrency;
		slot->max_qps = rec->max_qps;
		slot->burst = (rec->max_qps > 0)
			? pgb_effective_burst(rec->max_qps, rec->burst)
			: 0;
		slot->shadow = (rec->shadow != 0u);
		slot->in_use = true;

		pgb_slot_activate(slot);

		if (rec->rule_id > max_id)
			max_id = rec->rule_id;
	}

	/*
	 * Preserve a valid wrapped hdr.next_rule_id cursor whenever it lies in
	 * 1..INT32_MAX and does not collide with any persisted rule_id.
	 */
	next_id = hdr.next_rule_id;
	if (next_id == 0u ||
		next_id > (uint32_t) INT32_MAX ||
		(hdr.rule_count > 0 && pgb_u32_sorted_contains(ids, hdr.rule_count, next_id)))
	{
		uint32_t attempts;

		next_id = (max_id < (uint32_t) INT32_MAX) ? (max_id + 1u) : 1u;
		for (attempts = 0; attempts <= hdr.rule_count; attempts++)
		{
			if (hdr.rule_count == 0 ||
				!pgb_u32_sorted_contains(ids, hdr.rule_count, next_id))
				break;
			next_id = (next_id < (uint32_t) INT32_MAX) ? (next_id + 1u) : 1u;
		}
	}

	pgb_shmem->next_rule_id = next_id;
	pgb_shmem->persist_truncated = truncated;
	pgb_atomic_store_release_u32(&pgb_shmem->rule_count, load_count);
	pgb_atomic_store_release_u64(&pgb_shmem->rule_epoch, 1ULL);
	pgb_atomic_store_release_u64(&pgb_shmem->persisted_epoch,
								 truncated ? 0ULL : 1ULL);

	if (keys != NULL)
		pfree(keys);
	if (ids != NULL)
		pfree(ids);
	if (records != NULL)
		pfree(records);
	close(fd);

	if (load_count > 0)
		ereport(LOG,
				(errmsg("pgbreaker: loaded %u persisted rule(s) from \"%s\"",
						load_count, PGB_PERSIST_REL_PATH)));
	return;

fail_open:
	if (keys != NULL)
		pfree(keys);
	if (ids != NULL)
		pfree(ids);
	if (records != NULL)
		pfree(records);
	close(fd);
	pgb_reset_all_slots_locked();
	pgb_shmem->persist_truncated = inconclusive_oversize;
	pgb_atomic_store_release_u64(&pgb_shmem->persisted_epoch, 0ULL);
	if (inconclusive_oversize)
	{
		ereport(WARNING,
				(errmsg("pgbreaker: could not finish loading oversized rules file \"%s\" (%s); starting with zero rules and pausing persistence until pgbreaker.clear_rules()",
						PGB_PERSIST_REL_PATH,
						reason ? reason : "unknown error")));
	}
	else
	{
		ereport(WARNING,
				(errmsg("pgbreaker: ignoring corrupt or incompatible rules file \"%s\" (%s); starting with zero rules",
						PGB_PERSIST_REL_PATH,
						reason ? reason : "unknown error")));
	}
}
