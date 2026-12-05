/*-------------------------------------------------------------------------
 *
 * pgb_api.c
 *    SQL control-plane functions and observability views for pgbreaker:
 *      - pgbreaker.trip(query_id)
 *      - pgbreaker.set_rule(query_id, db_name, role_name, max_concurrency,
 *                           max_qps, burst, shadow)
 *      - pgbreaker.remove_rule(rule_id)
 *      - pgbreaker.clear_rules()
 *      - pgbreaker.reset_stats()
 *      - pgbreaker.rules_view()  (backs pgbreaker.rules)
 *      - pgbreaker.status_view() (backs pgbreaker.status)
 *
 * All mutating functions enforce superuser() in C (in addition to SQL REVOKE
 * FROM PUBLIC), are non-transactional, and avoid SPI / catalog writes (so
 * read-only hot standbys can trip queries locally). Rule mutators (trip,
 * set_rule, remove_rule, clear_rules) publish in-memory state immediately
 * under a brief LWLock and persist atomically after unlocking; reset_stats()
 * is memory-only.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_pg.h"

#include <limits.h>
#include <stdlib.h>

#include "commands/dbcommands.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

PG_FUNCTION_INFO_V1(pgb_sql_trip);
PG_FUNCTION_INFO_V1(pgb_sql_set_rule);
PG_FUNCTION_INFO_V1(pgb_sql_remove_rule);
PG_FUNCTION_INFO_V1(pgb_sql_clear_rules);
PG_FUNCTION_INFO_V1(pgb_sql_reset_stats);
PG_FUNCTION_INFO_V1(pgb_sql_rules_view);
PG_FUNCTION_INFO_V1(pgb_sql_status_view);

#define PGB_RULES_VIEW_COLS       14
#define PGB_STATUS_VIEW_COLS      8
#define PGB_QUIESCENT_MAX_RETRIES 1000

typedef struct PgbRuleViewRow
{
	uint32_t   rule_id;
	PgbRuleKey key;
	int32_t    max_concurrency;
	int32_t    max_qps;
	int32_t    burst;
	bool       shadow;
	uint32_t   active_count;
	uint64_t   hits_total;
	uint64_t   rejects_total;
	uint64_t   shadows_total;
} PgbRuleViewRow;

static void pgb_require_superuser(const char *func_name);
static void pgb_require_shmem(void);
static uint64_t pgb_bump_epoch_locked(void);
static uint32_t pgb_count_active_locked(void);
static uint32_t pgb_alloc_rule_id_locked(void);
static uint32_t pgb_upsert_rule(int64_t query_id,
								Oid db_oid,
								Oid role_oid,
								int32_t max_concurrency,
								int32_t max_qps,
								int32_t burst,
								bool shadow);
static int pgb_rule_view_row_cmp(const void *a, const void *b);
static ReturnSetInfo *pgb_init_srf(FunctionCallInfo fcinfo);

static void
pgb_require_superuser(const char *func_name)
{
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to call pgbreaker.%s()", func_name)));
}

static void
pgb_require_shmem(void)
{
	if (pgb_shmem == NULL || pgb_slots == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pgbreaker must be loaded via shared_preload_libraries")));
}

static uint64_t
pgb_bump_epoch_locked(void)
{
	uint64_t next_epoch;

	next_epoch = pgb_atomic_load_relaxed_u64(&pgb_shmem->rule_epoch) + 1ULL;
	if (next_epoch == 0ULL)
		next_epoch = 1ULL;
	pgb_atomic_store_release_u64(&pgb_shmem->rule_epoch, next_epoch);
	return next_epoch;
}

static uint32_t
pgb_count_active_locked(void)
{
	uint32_t i;
	uint32_t active = 0u;

	for (i = 0; i < pgb_shmem->max_rules; i++)
	{
		if (pgb_slots[i].in_use)
			active++;
	}
	return active;
}

static uint32_t
pgb_alloc_rule_id_locked(void)
{
	uint32_t candidate;
	uint32_t attempts;

	candidate = pgb_shmem->next_rule_id;
	if (candidate == 0u || candidate > (uint32_t) INT32_MAX)
		candidate = 1u;

	for (attempts = 0; attempts <= pgb_shmem->max_rules; attempts++)
	{
		bool     in_use = false;
		uint32_t i;

		for (i = 0; i < pgb_shmem->max_rules; i++)
		{
			if (pgb_slots[i].in_use && pgb_slots[i].rule_id == candidate)
			{
				in_use = true;
				break;
			}
		}

		if (!in_use)
		{
			pgb_shmem->next_rule_id = (candidate < (uint32_t) INT32_MAX)
				? (candidate + 1u)
				: 1u;
			return candidate;
		}

		candidate = (candidate < (uint32_t) INT32_MAX) ? (candidate + 1u) : 1u;
	}

	/* Unreachable when a free slot exists; fallback safely. */
	pgb_shmem->next_rule_id = 1u;
	return 1u;
}

static uint32_t
pgb_upsert_rule(int64_t query_id,
				Oid db_oid,
				Oid role_oid,
				int32_t max_concurrency,
				int32_t max_qps,
				int32_t burst,
				bool shadow)
{
	PgbRuleKey key;
	uint32_t   rule_id = 0u;
	int32_t    eff_burst;
	int32_t    found_idx = -1;
	int32_t    free_idx = -1;
	int32_t    busy_free_idx = -1;
	int        busy_retries = 0;
	uint64_t   flush_epoch = 0ULL;
	bool       need_flush = false;
	uint32_t   i;

	if (max_concurrency < PGB_UNLIMITED)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("max_concurrency must be -1 (unlimited), 0 (trip), or a positive integer")));

	if (max_qps < PGB_UNLIMITED || max_qps == 0 || max_qps > PGB_GCRA_MAX_QPS)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("max_qps must be -1 (unlimited) or between 1 and %d",
						PGB_GCRA_MAX_QPS)));

	if (burst < 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("burst must be 0 (default) or a positive integer")));

	eff_burst = (max_qps > 0) ? pgb_effective_burst(max_qps, burst) : 0;

	key.query_id = query_id;
	key.db_oid = (uint32_t) db_oid;
	key.role_oid = (uint32_t) role_oid;

	/*
	 * Acquire brief LW_EXCLUSIVE on lock to locate an existing key or a
	 * quiescent unused slot (bounded wait if a retired slot is momentarily
	 * pinned by a lock-free evaluator).
	 */
	for (;;)
	{
		found_idx = -1;
		free_idx = -1;
		busy_free_idx = -1;

		LWLockAcquire(pgb_shmem->lock, LW_EXCLUSIVE);

		for (i = 0; i < pgb_shmem->max_rules; i++)
		{
			if (pgb_slots[i].in_use)
			{
				if (pgb_key_equal(pgb_slots[i].key, key))
				{
					found_idx = (int32_t) i;
					break;
				}
			}
			else if (free_idx < 0)
			{
				if (pgb_slot_is_quiescent(&pgb_slots[i]))
					free_idx = (int32_t) i;
				else if (busy_free_idx < 0)
					busy_free_idx = (int32_t) i;
			}
		}

		if (found_idx >= 0 || free_idx >= 0)
			break;

		if (busy_free_idx >= 0)
		{
			LWLockRelease(pgb_shmem->lock);
			if (busy_retries >= PGB_QUIESCENT_MAX_RETRIES)
				ereport(ERROR,
						(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
						 errmsg("pgbreaker: rule slot is temporarily busy; retry")));
			busy_retries++;
			CHECK_FOR_INTERRUPTS();
			pg_usleep(100L);
			continue;
		}

		{
			uint32_t cap = pgb_shmem->max_rules;

			LWLockRelease(pgb_shmem->lock);
			ereport(ERROR,
					(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
					 errmsg("pgbreaker: rule table is full (max_rules=%u)", cap)));
		}
	}

	if (found_idx >= 0)
	{
		PgbRuleSlot *slot = &pgb_slots[found_idx];

		rule_id = slot->rule_id;

		if (slot->max_concurrency == max_concurrency &&
			slot->max_qps == max_qps &&
			slot->burst == eff_burst &&
			slot->shadow == shadow)
		{
			/*
			 * True idempotent no-op: do not bump rule_gen or rule_epoch.
			 * Retry persistence ONLY if an explicit earlier mutation failed to
			 * persist and persistence is not paused due to startup truncation.
			 */
			uint64_t cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
			uint64_t pers_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch);

			if (pgb_shmem->persist_save_pending &&
				pers_epoch < cur_epoch &&
				!pgb_shmem->persist_truncated)
			{
				flush_epoch = cur_epoch;
				need_flush = true;
			}
		}
		else
		{
			/*
			 * Live policy edit on an existing key: update fields in place
			 * WITHOUT bumping rule_gen or zeroing active_state / gcra_tat_ns,
			 * preserving live concurrency holders and GCRA debt.
			 */
			slot->max_concurrency = max_concurrency;
			slot->max_qps = max_qps;
			slot->burst = eff_burst;
			slot->shadow = shadow;
			pgb_shmem->persist_save_pending = true;
			flush_epoch = pgb_bump_epoch_locked();
			need_flush = true;
		}
	}
	else
	{
		PgbRuleSlot *slot = &pgb_slots[free_idx];

		rule_id = pgb_alloc_rule_id_locked();
		slot->rule_id = rule_id;
		slot->key = key;
		slot->max_concurrency = max_concurrency;
		slot->max_qps = max_qps;
		slot->burst = eff_burst;
		slot->shadow = shadow;
		slot->in_use = true;
		pgb_slot_activate(slot);

		pgb_atomic_store_release_u32(&pgb_shmem->rule_count,
									 pgb_count_active_locked());
		pgb_shmem->persist_save_pending = true;
		flush_epoch = pgb_bump_epoch_locked();
		need_flush = true;
	}

	/* Publish in-memory state immediately BEFORE disk persistence. */
	LWLockRelease(pgb_shmem->lock);

	if (need_flush)
		pgb_persist_flush(flush_epoch);

	return rule_id;
}

/*
 * pgbreaker.trip(query_id bigint) RETURNS integer
 */
Datum
pgb_sql_trip(PG_FUNCTION_ARGS)
{
	int64    query_id;
	uint32_t rule_id;

	pgb_require_superuser("trip");
	pgb_require_shmem();

	if (PG_ARGISNULL(0))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("query_id cannot be NULL for pgbreaker.trip()")));

	query_id = PG_GETARG_INT64(0);
	if (query_id == 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("query_id must be non-zero for pgbreaker.trip(); use pgbreaker.set_rule(query_id => 0, max_concurrency => 0) for an instance-wide trip")));

	rule_id = pgb_upsert_rule((int64_t) query_id,
							  InvalidOid,
							  InvalidOid,
							  0,
							  PGB_UNLIMITED,
							  0,
							  false);
	PG_RETURN_INT32((int32) rule_id);
}

/*
 * pgbreaker.set_rule(query_id bigint, db_name text, role_name text,
 *                    max_concurrency int4, max_qps int4, burst int4,
 *                    shadow bool) RETURNS integer
 */
Datum
pgb_sql_set_rule(PG_FUNCTION_ARGS)
{
	int64    query_id;
	Oid      db_oid = InvalidOid;
	Oid      role_oid = InvalidOid;
	int32    max_concurrency;
	int32    max_qps;
	int32    burst;
	bool     shadow;
	uint32_t rule_id;

	pgb_require_superuser("set_rule");
	pgb_require_shmem();

	if (PG_ARGISNULL(0))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("query_id cannot be NULL; pass 0 for wildcard")));
	if (PG_ARGISNULL(3))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("max_concurrency cannot be NULL; pass -1 for unlimited")));
	if (PG_ARGISNULL(4))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("max_qps cannot be NULL; pass -1 for unlimited")));
	if (PG_ARGISNULL(5))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("burst cannot be NULL; pass 0 for default")));
	if (PG_ARGISNULL(6))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("shadow cannot be NULL")));

	query_id = PG_GETARG_INT64(0);

	if (!PG_ARGISNULL(1))
	{
		char *dbname = text_to_cstring(PG_GETARG_TEXT_PP(1));

		db_oid = get_database_oid(dbname, false);
		pfree(dbname);
	}

	if (!PG_ARGISNULL(2))
	{
		char *rolename = text_to_cstring(PG_GETARG_TEXT_PP(2));

		role_oid = get_role_oid(rolename, false);
		pfree(rolename);
	}

	max_concurrency = PG_GETARG_INT32(3);
	max_qps = PG_GETARG_INT32(4);
	burst = PG_GETARG_INT32(5);
	shadow = PG_GETARG_BOOL(6);

	rule_id = pgb_upsert_rule((int64_t) query_id,
							  db_oid,
							  role_oid,
							  (int32_t) max_concurrency,
							  (int32_t) max_qps,
							  (int32_t) burst,
							  shadow);
	PG_RETURN_INT32((int32) rule_id);
}

/*
 * pgbreaker.remove_rule(rule_id integer) RETURNS boolean
 */
Datum
pgb_sql_remove_rule(PG_FUNCTION_ARGS)
{
	int32    target_id;
	bool     removed = false;
	bool     need_flush = false;
	uint64_t flush_epoch = 0ULL;
	uint32_t i;

	pgb_require_superuser("remove_rule");
	pgb_require_shmem();

	if (PG_ARGISNULL(0))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("rule_id cannot be NULL for pgbreaker.remove_rule()")));

	target_id = PG_GETARG_INT32(0);

	LWLockAcquire(pgb_shmem->lock, LW_EXCLUSIVE);

	if (target_id > 0)
	{
		for (i = 0; i < pgb_shmem->max_rules; i++)
		{
			if (pgb_slots[i].in_use &&
				pgb_slots[i].rule_id == (uint32_t) target_id)
			{
				pgb_slots[i].in_use = false;
				pgb_slot_retire(&pgb_slots[i]);
				removed = true;
				break;
			}
		}
	}

	if (removed)
	{
		pgb_atomic_store_release_u32(&pgb_shmem->rule_count,
									 pgb_count_active_locked());
		pgb_shmem->persist_save_pending = true;
		flush_epoch = pgb_bump_epoch_locked();
		need_flush = true;
	}
	else
	{
		uint64_t cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
		uint64_t pers_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch);

		if (pgb_shmem->persist_save_pending &&
			pers_epoch < cur_epoch &&
			!pgb_shmem->persist_truncated)
		{
			flush_epoch = cur_epoch;
			need_flush = true;
		}
	}

	LWLockRelease(pgb_shmem->lock);

	if (need_flush)
		pgb_persist_flush(flush_epoch);

	PG_RETURN_BOOL(removed);
}

/*
 * pgbreaker.clear_rules() RETURNS integer
 */
Datum
pgb_sql_clear_rules(PG_FUNCTION_ARGS)
{
	int32    cleared = 0;
	bool     was_truncated;
	bool     need_flush = false;
	uint64_t flush_epoch = 0ULL;
	uint32_t i;

	pgb_require_superuser("clear_rules");
	pgb_require_shmem();

	LWLockAcquire(pgb_shmem->lock, LW_EXCLUSIVE);

	was_truncated = pgb_shmem->persist_truncated;

	for (i = 0; i < pgb_shmem->max_rules; i++)
	{
		if (pgb_slots[i].in_use)
		{
			pgb_slots[i].in_use = false;
			pgb_slot_retire(&pgb_slots[i]);
			cleared++;
		}
	}

	pgb_atomic_store_release_u32(&pgb_shmem->rule_count, 0u);
	pgb_shmem->persist_truncated = false;

	if (cleared > 0 || was_truncated)
	{
		pgb_shmem->persist_save_pending = true;
		flush_epoch = pgb_bump_epoch_locked();
		need_flush = true;
	}
	else
	{
		uint64_t cur_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
		uint64_t pers_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch);

		if (pers_epoch < cur_epoch)
		{
			/* Explicit clear_rules() intentionally establishes a clean empty file. */
			pgb_shmem->persist_save_pending = true;
			flush_epoch = cur_epoch;
			need_flush = true;
		}
	}

	LWLockRelease(pgb_shmem->lock);

	if (need_flush)
		pgb_persist_flush(flush_epoch);

	PG_RETURN_INT32(cleared);
}

/*
 * pgbreaker.reset_stats() RETURNS void
 *
 * Memory-only reset of cumulative decision counters (allows/rejects/shadows).
 * Acquires LW_EXCLUSIVE so concurrent rules_view() snapshots cannot straddle
 * a reset. Safety invariant: NEVER modifies active_count (active_state),
 * eval_state, gcra_tat_ns, or rule_gen.
 */
Datum
pgb_sql_reset_stats(PG_FUNCTION_ARGS)
{
	uint32_t i;

	pgb_require_superuser("reset_stats");
	pgb_require_shmem();

	LWLockAcquire(pgb_shmem->lock, LW_EXCLUSIVE);

	for (i = 0; i < pgb_shmem->max_rules; i++)
	{
		if (pgb_slots[i].in_use)
			pgb_slot_reset_stats(&pgb_slots[i]);
	}

	LWLockRelease(pgb_shmem->lock);

	PG_RETURN_VOID();
}

static ReturnSetInfo *
pgb_init_srf(FunctionCallInfo fcinfo)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;

#if PGB_HAS_INIT_MATERIALIZED_SRF
	InitMaterializedSRF(fcinfo, 0);
	return rsinfo;
#else
	TupleDesc     tupdesc;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;

	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));

	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not allowed in this context")));

	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("function returning record called in context that cannot accept type record")));

	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->setDesc = CreateTupleDescCopy(tupdesc);

	MemoryContextSwitchTo(oldcontext);
	return rsinfo;
#endif
}

static int
pgb_rule_view_row_cmp(const void *a, const void *b)
{
	const PgbRuleViewRow *ra = (const PgbRuleViewRow *) a;
	const PgbRuleViewRow *rb = (const PgbRuleViewRow *) b;

	if (ra->rule_id < rb->rule_id)
		return -1;
	if (ra->rule_id > rb->rule_id)
		return 1;
	return 0;
}

/*
 * pgbreaker.rules_view() RETURNS SETOF record
 */
Datum
pgb_sql_rules_view(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo;
	PgbRuleViewRow *rows;
	uint32_t        count = 0u;
	uint32_t        i;

	pgb_require_shmem();
	rsinfo = pgb_init_srf(fcinfo);

	rows = (PgbRuleViewRow *) palloc(sizeof(PgbRuleViewRow) *
									 (size_t) pgb_shmem->max_rules);

	/* Snapshot shared memory under LW_SHARED; never do catalog lookups locked. */
	LWLockAcquire(pgb_shmem->lock, LW_SHARED);

	for (i = 0; i < pgb_shmem->max_rules; i++)
	{
		PgbRuleSlot *slot = &pgb_slots[i];

		if (!slot->in_use)
			continue;

		rows[count].rule_id = slot->rule_id;
		rows[count].key = slot->key;
		rows[count].max_concurrency = slot->max_concurrency;
		rows[count].max_qps = slot->max_qps;
		rows[count].burst = slot->burst;
		rows[count].shadow = slot->shadow;
		rows[count].active_count = pgb_slot_active_count(slot);
		pgb_slot_read_stats(slot,
							&rows[count].hits_total,
							&rows[count].rejects_total,
							&rows[count].shadows_total);
		count++;
	}

	LWLockRelease(pgb_shmem->lock);

	if (count > 1)
		qsort(rows, (size_t) count, sizeof(PgbRuleViewRow), pgb_rule_view_row_cmp);

	for (i = 0; i < count; i++)
	{
		const PgbRuleViewRow *r = &rows[i];
		Datum                 values[PGB_RULES_VIEW_COLS];
		bool                  nulls[PGB_RULES_VIEW_COLS];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		values[0] = Int32GetDatum((int32) r->rule_id);
		values[1] = Int64GetDatum((int64) r->key.query_id);
		values[2] = ObjectIdGetDatum((Oid) r->key.db_oid);

		if (r->key.db_oid != InvalidOid)
		{
			char *dbname = get_database_name((Oid) r->key.db_oid);

			if (dbname != NULL)
			{
				values[3] = CStringGetTextDatum(dbname);
				pfree(dbname);
			}
			else
				nulls[3] = true;
		}
		else
			nulls[3] = true;

		values[4] = ObjectIdGetDatum((Oid) r->key.role_oid);

		if (r->key.role_oid != InvalidOid)
		{
			char *rolname = GetUserNameFromId((Oid) r->key.role_oid, true);

			if (rolname != NULL)
			{
				values[5] = CStringGetTextDatum(rolname);
				pfree(rolname);
			}
			else
				nulls[5] = true;
		}
		else
			nulls[5] = true;

		values[6] = Int32GetDatum((int32) r->max_concurrency);
		values[7] = Int32GetDatum((int32) r->max_qps);
		values[8] = Int32GetDatum((int32) r->burst);
		values[9] = BoolGetDatum(r->shadow);
		values[10] = Int32GetDatum((int32) r->active_count);
		values[11] = Int64GetDatum((int64) r->hits_total);
		values[12] = Int64GetDatum((int64) r->rejects_total);
		values[13] = Int64GetDatum((int64) r->shadows_total);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);

		if (!nulls[3])
			pfree(DatumGetPointer(values[3]));
		if (!nulls[5])
			pfree(DatumGetPointer(values[5]));
	}

	pfree(rows);
	return (Datum) 0;
}

/*
 * pgbreaker.status_view() RETURNS SETOF record
 */
Datum
pgb_sql_status_view(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo;
	Datum          values[PGB_STATUS_VIEW_COLS];
	bool           nulls[PGB_STATUS_VIEW_COLS];
	uint64_t       epoch;
	uint64_t       pers_epoch;
	uint32_t       count;
	uint32_t       max_rules;
	bool           truncated;
	bool           persisted;
	bool           can_see_full_path;
	char          *persist_path;

	pgb_require_shmem();
	rsinfo = pgb_init_srf(fcinfo);

	memset(values, 0, sizeof(values));
	memset(nulls, 0, sizeof(nulls));

	/* Take a consistent snapshot of shared status metadata under LW_SHARED. */
	LWLockAcquire(pgb_shmem->lock, LW_SHARED);
	epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->rule_epoch);
	pers_epoch = pgb_atomic_load_acquire_u64(&pgb_shmem->persisted_epoch);
	truncated = pgb_shmem->persist_truncated;
	count = pgb_atomic_load_acquire_u32(&pgb_shmem->rule_count);
	max_rules = pgb_shmem->max_rules;
	LWLockRelease(pgb_shmem->lock);

	persisted = (pers_epoch == epoch && !truncated);

	/* Only expose absolute DataDir path to superusers / pg_read_all_settings. */
	can_see_full_path = superuser() ||
		has_privs_of_role(GetUserId(), ROLE_PG_READ_ALL_SETTINGS);

	if (can_see_full_path && DataDir != NULL)
		persist_path = psprintf("%s/%s", DataDir, PGB_PERSIST_REL_PATH);
	else
		persist_path = pstrdup(PGB_PERSIST_REL_PATH);

	values[0] = BoolGetDatum(pgb_enabled);
	values[1] = BoolGetDatum(pgb_global_shadow);
	values[2] = BoolGetDatum(pgb_log_rejects);
	values[3] = Int64GetDatum((int64) epoch);
	values[4] = Int32GetDatum((int32) count);
	values[5] = Int32GetDatum((int32) max_rules);
	values[6] = CStringGetTextDatum(persist_path);
	values[7] = BoolGetDatum(persisted);

	tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	pfree(DatumGetPointer(values[6]));
	pfree(persist_path);

	return (Datum) 0;
}
