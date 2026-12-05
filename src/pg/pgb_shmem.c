/*-------------------------------------------------------------------------
 *
 * pgb_shmem.c
 *    Fixed shared memory management, backend-local epoch-driven snapshot
 *    refresh, and atomic CRC32C file persistence ($PGDATA/pg_stat/pgbreaker.rules).
 *
 * Zero Background Worker, zero SPI, works identically on primary and
 * read-only hot standby nodes, and Fail-Opens on missing or corrupt files.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_pg.h"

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

static void pgb_shmem_request(void);
static void pgb_shmem_startup(void);
static pg_crc32c pgb_compute_persist_crc(const PgbPersistHeader *hdr,
										 const PgbPersistRule *rules,
										 uint32_t rule_count);
static bool pgb_write_all(int fd, const void *buf, size_t len);
static bool pgb_read_all(int fd, void *buf, size_t len);
static bool pgb_persist_rule_valid(const PgbPersistRule *rec);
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
 * Install shared memory request and startup hooks (PG 14 - 19 compatible).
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
	pgb_atomic_store_release_u32(&pgb_shmem->rule_count, 0u);
	pgb_atomic_store_release_u64(&pgb_shmem->rule_epoch, 1ULL);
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

		pgb_atomic_init_u64(&pgb_shmem->rule_epoch, 1ULL);
		pgb_atomic_init_u32(&pgb_shmem->rule_count, 0u);
		pgb_atomic_init_u64(&pgb_shmem->last_log_window_sec, 0ULL);
		pgb_atomic_init_u32(&pgb_shmem->log_window_count, 0u);

		pgb_reset_all_slots_locked();

		/* Fail-Open startup load from $PGDATA/pg_stat/pgbreaker.rules. */
		pgb_persist_load_locked();
	}

	LWLockRelease(AddinShmemInitLock);
}

/*
 * Return the backend-local read-only snapshot, refreshing lazily ONLY when
 * rule_epoch changes (or when force_refresh is requested after a stale-gen
 * race). Steady-state hot path acquires ZERO LWLocks and does ZERO allocations.
 */
PgbLocalSnapshot *
pgb_snapshot_get(bool force_refresh)
{
	uint64_t cur_epoch;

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
	pgb_snapshot_rebuild(&pgb_snapshot,
						 pgb_slots,
						 pgb_shmem->max_rules,
						 cur_epoch);
	LWLockRelease(pgb_shmem->lock);

	return &pgb_snapshot;
}

/*
 * Copy all active rules into caller-provided `out_rules` (length >= max_rules).
 * Caller must hold pgb_shmem->lock (LW_SHARED or LW_EXCLUSIVE).
 */
uint32_t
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
 * write-temp -> pg_fsync -> durable_rename. Caller must hold persist_lock.
 *
 * On I/O failure (e.g. disk full), emits WARNING and returns without aborting
 * so in-memory emergency trips still protect the node immediately.
 */
void
pgb_persist_save_rules(const PgbPersistRule *rules,
					   uint32_t rule_count,
					   uint32_t next_rule_id)
{
	PgbPersistHeader hdr;
	int              fd;
	int              save_errno;

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = PGB_PERSIST_MAGIC;
	hdr.version = PGB_PERSIST_VERSION;
	hdr.rule_count = rule_count;
	hdr.next_rule_id = next_rule_id;
	hdr.crc = pgb_compute_persist_crc(&hdr, rules, rule_count);

	fd = BasicOpenFilePerm(PGB_PERSIST_TMP_REL_PATH,
						   O_WRONLY | O_CREAT | O_TRUNC | PG_BINARY,
						   pg_file_create_mode);
	if (fd < 0 && errno == ENOENT)
	{
		/* Ensure pg_stat directory exists and retry once. */
		(void) MakePGDirectory(PGSTAT_STAT_PERMANENT_DIRECTORY);
		fd = BasicOpenFilePerm(PGB_PERSIST_TMP_REL_PATH,
							   O_WRONLY | O_CREAT | O_TRUNC | PG_BINARY,
							   pg_file_create_mode);
	}
	if (fd < 0)
	{
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not create temporary rules file \"%s\": %m",
						PGB_PERSIST_TMP_REL_PATH)));
		return;
	}

	if (!pgb_write_all(fd, &hdr, sizeof(hdr)) ||
		(rule_count > 0 &&
		 !pgb_write_all(fd, rules, (size_t) rule_count * sizeof(PgbPersistRule))))
	{
		save_errno = errno;
		close(fd);
		(void) unlink(PGB_PERSIST_TMP_REL_PATH);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not write temporary rules file \"%s\": %m",
						PGB_PERSIST_TMP_REL_PATH)));
		return;
	}

	if (pg_fsync(fd) != 0)
	{
		save_errno = errno;
		close(fd);
		(void) unlink(PGB_PERSIST_TMP_REL_PATH);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not fsync temporary rules file \"%s\": %m",
						PGB_PERSIST_TMP_REL_PATH)));
		return;
	}

	if (close(fd) != 0)
	{
		save_errno = errno;
		(void) unlink(PGB_PERSIST_TMP_REL_PATH);
		errno = save_errno;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("pgbreaker: could not close temporary rules file \"%s\": %m",
						PGB_PERSIST_TMP_REL_PATH)));
		return;
	}

	if (durable_rename(PGB_PERSIST_TMP_REL_PATH, PGB_PERSIST_REL_PATH, WARNING) != 0)
	{
		(void) unlink(PGB_PERSIST_TMP_REL_PATH);
		return;
	}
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

/*
 * Fail-Open loader called once during shmem_startup_hook.
 * Missing or corrupt persistence files NEVER block PostgreSQL startup.
 */
static void
pgb_persist_load_locked(void)
{
	int               fd;
	struct stat       st;
	PgbPersistHeader  hdr;
	PgbPersistRule   *records = NULL;
	pg_crc32c         computed_crc;
	uint64_t          expected_size;
	uint32_t          load_count;
	uint32_t          max_id = 0u;
	uint32_t          next_id;
	uint32_t          i;
	uint32_t          j;
	const char       *reason = NULL;

	fd = BasicOpenFile(PGB_PERSIST_REL_PATH, O_RDONLY | PG_BINARY);
	if (fd < 0)
	{
		if (errno == ENOENT)
			return;  /* Normal clean startup with no persisted rules yet. */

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

	if (hdr.rule_count > 0)
	{
		size_t bytes;

		bytes = (size_t) hdr.rule_count * sizeof(PgbPersistRule);
		records = (PgbPersistRule *) palloc_extended(bytes, MCXT_ALLOC_NO_OOM);
		if (records == NULL)
		{
			reason = "out of memory allocating load buffer";
			goto fail_open;
		}

		if (!pgb_read_all(fd, records, bytes))
		{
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

	/* Validate every record before populating shared memory. */
	for (i = 0; i < hdr.rule_count; i++)
	{
		PgbRuleKey ki;

		if (!pgb_persist_rule_valid(&records[i]))
		{
			reason = "invalid rule field bounds";
			goto fail_open;
		}

		ki.query_id = records[i].query_id;
		ki.db_oid = records[i].db_oid;
		ki.role_oid = records[i].role_oid;

		for (j = 0; j < i; j++)
		{
			PgbRuleKey kj;

			if (records[j].rule_id == records[i].rule_id)
			{
				reason = "duplicate rule_id";
				goto fail_open;
			}
			kj.query_id = records[j].query_id;
			kj.db_oid = records[j].db_oid;
			kj.role_oid = records[j].role_oid;
			if (pgb_key_equal(ki, kj))
			{
				reason = "duplicate rule key";
				goto fail_open;
			}
		}
	}

	load_count = hdr.rule_count;
	if (load_count > pgb_shmem->max_rules)
	{
		ereport(WARNING,
				(errmsg("pgbreaker: rules file \"%s\" contains %u rules, exceeding pgbreaker.max_rules=%u; loading first %u rules",
						PGB_PERSIST_REL_PATH,
						hdr.rule_count,
						pgb_shmem->max_rules,
						pgb_shmem->max_rules)));
		load_count = pgb_shmem->max_rules;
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

		pgb_slot_reset_stats(slot);
		pgb_slot_bump_gen(slot);

		if (rec->rule_id > max_id)
			max_id = rec->rule_id;
	}

	next_id = hdr.next_rule_id;
	if (next_id == 0u || next_id <= max_id || next_id > (uint32_t) INT32_MAX)
	{
		if (max_id < (uint32_t) INT32_MAX)
			next_id = max_id + 1u;
		else
			next_id = 1u;
	}

	pgb_shmem->next_rule_id = next_id;
	pgb_atomic_store_release_u32(&pgb_shmem->rule_count, load_count);
	pgb_atomic_store_release_u64(&pgb_shmem->rule_epoch, 1ULL);

	if (records != NULL)
		pfree(records);
	close(fd);

	if (load_count > 0)
		ereport(LOG,
				(errmsg("pgbreaker: loaded %u persisted rule(s) from \"%s\"",
						load_count, PGB_PERSIST_REL_PATH)));
	return;

fail_open:
	if (records != NULL)
		pfree(records);
	close(fd);
	pgb_reset_all_slots_locked();
	ereport(WARNING,
			(errmsg("pgbreaker: ignoring corrupt or incompatible rules file \"%s\" (%s); starting with zero rules",
					PGB_PERSIST_REL_PATH,
					reason ? reason : "unknown error")));
}
