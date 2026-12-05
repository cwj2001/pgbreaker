/*-------------------------------------------------------------------------
 *
 * pgb_hooks.c
 *    PostgreSQL module initialization, GUC definitions, lock-free executor
 *    hooks, and leak-proof transaction/subtransaction/exit callbacks.
 *
 * Hot-path budget:
 *   - ZERO LWLock acquisitions (snapshot refreshed only on rule_epoch change)
 *   - ZERO malloc/palloc and ZERO string operations
 *   - ZERO clock syscalls unless matched rule sets max_qps > 0
 *   - <5ns bypass when disabled or rule_count == 0
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_pg.h"

#include <time.h>

#include "access/parallel.h"
#include "access/xact.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "miscadmin.h"
#if defined(__has_include)
#if __has_include("nodes/queryjumble.h")
#include "nodes/queryjumble.h"
#else
#include "utils/queryjumble.h"
#endif
#elif PG_VERSION_NUM >= 160000
#include "nodes/queryjumble.h"
#else
#include "utils/queryjumble.h"
#endif
#include "storage/ipc.h"
#include "utils/acl.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/syscache.h"

#ifdef PG_MODULE_MAGIC_EXT
PG_MODULE_MAGIC_EXT(
	.name = "pgbreaker",
	.version = PGB_VERSION
);
#else
PG_MODULE_MAGIC;
#endif

/* -------------------------------------------------------------------------
 * GUC Backing Variables (4 GUCs total)
 * -------------------------------------------------------------------------
 */
bool pgb_enabled = true;
bool pgb_global_shadow = false;
int  pgb_max_rules = (int) PGB_DEFAULT_MAX_RULES;
bool pgb_log_rejects = false;

/* Chained executor hooks. */
static ExecutorStart_hook_type  prev_ExecutorStart = NULL;
static ExecutorRun_hook_type    prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type    prev_ExecutorEnd = NULL;

/* Per-backend execution ledger, nesting counter, and role exemption cache. */
static PgbSlotLedger pgb_ledger;
static int           pgb_nesting_level = 0;
static bool          pgb_backend_init_done = false;
static Oid           pgb_exempt_role_oid = InvalidOid;
static bool          pgb_exempt_cached_val = false;
static bool          pgb_exempt_cache_valid = false;

static void pgb_ExecutorStart(QueryDesc *queryDesc, int eflags);
#if PG_VERSION_NUM >= 180000
static void pgb_ExecutorRun(QueryDesc *queryDesc,
							ScanDirection direction,
							uint64 count);
#else
static void pgb_ExecutorRun(QueryDesc *queryDesc,
							ScanDirection direction,
							uint64 count,
							bool execute_once);
#endif
static void pgb_ExecutorFinish(QueryDesc *queryDesc);
static void pgb_ExecutorEnd(QueryDesc *queryDesc);
static void pgb_xact_callback(XactEvent event, void *arg);
static void pgb_subxact_callback(SubXactEvent event,
								 SubTransactionId mySubid,
								 SubTransactionId parentSubid,
								 void *arg);
static void pgb_shmem_exit(int code, Datum arg);
static void pgb_role_cache_inval(Datum arg, int cacheid, uint32 hashvalue);
static void pgb_ensure_backend_init(void);
static bool pgb_is_exempt_role(Oid role_oid);
static uint64_t pgb_monotonic_ns(void);
static bool pgb_should_log_reject(uint64_t now_ns);
static void pgb_release_slot_entry(uint32_t slot_idx, uint64_t rule_gen);
static void pgb_ledger_release_cb(uint32_t slot_idx,
								  uint64_t rule_gen,
								  void *ctx);

/*
 * Extension entry point invoked during shared_preload_libraries loading.
 */
void
_PG_init(void)
{
	if (!process_shared_preload_libraries_in_progress)
		return;

	DefineCustomBoolVariable(
		"pgbreaker.enabled",
		"Enable or bypass pgbreaker circuit breaker and rate limiter.",
		NULL,
		&pgb_enabled,
		true,
		PGC_SIGHUP,
		0,
		NULL,
		NULL,
		NULL);

	DefineCustomBoolVariable(
		"pgbreaker.shadow",
		"Observe and count rule violations globally without rejecting queries.",
		NULL,
		&pgb_global_shadow,
		false,
		PGC_SIGHUP,
		0,
		NULL,
		NULL,
		NULL);

	DefineCustomIntVariable(
		"pgbreaker.max_rules",
		"Maximum number of circuit breaker rules allocated in shared memory.",
		NULL,
		&pgb_max_rules,
		(int) PGB_DEFAULT_MAX_RULES,
		(int) PGB_MIN_RULES,
		(int) PGB_MAX_RULES_LIMIT,
		PGC_POSTMASTER,
		0,
		NULL,
		NULL,
		NULL);

	DefineCustomBoolVariable(
		"pgbreaker.log_rejects",
		"Emit rate-limited server log entries when queries are rejected.",
		NULL,
		&pgb_log_rejects,
		false,
		PGC_SIGHUP,
		0,
		NULL,
		NULL,
		NULL);

#if PG_VERSION_NUM >= 150000
	MarkGUCPrefixReserved("pgbreaker");
#else
	EmitWarningsOnPlaceholders("pgbreaker");
#endif

	pgb_shmem_install_hooks();

	/* Enable core query_id computation when compute_query_id = 'auto'. */
	EnableQueryId();

	prev_ExecutorStart = ExecutorStart_hook;
	ExecutorStart_hook = pgb_ExecutorStart;

	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = pgb_ExecutorRun;

	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = pgb_ExecutorFinish;

	prev_ExecutorEnd = ExecutorEnd_hook;
	ExecutorEnd_hook = pgb_ExecutorEnd;

	RegisterXactCallback(pgb_xact_callback, NULL);
	RegisterSubXactCallback(pgb_subxact_callback, NULL);
}

static void
pgb_role_cache_inval(Datum arg, int cacheid, uint32 hashvalue)
{
	(void) arg;
	(void) cacheid;
	(void) hashvalue;
	pgb_exempt_cache_valid = false;
}

/*
 * Lazily initialize per-backend state after fork() / on_exit_reset().
 * Registering before_shmem_exit here (instead of in postmaster _PG_init)
 * guarantees every forked client backend runs pgb_shmem_exit on FATAL or
 * pg_terminate_backend().
 */
static void
pgb_ensure_backend_init(void)
{
	if (pgb_backend_init_done)
		return;

	pgb_ledger_init(&pgb_ledger);
	pgb_exempt_cache_valid = false;
	pgb_exempt_role_oid = InvalidOid;

	before_shmem_exit(pgb_shmem_exit, (Datum) 0);

	CacheRegisterSyscacheCallback(AUTHOID, pgb_role_cache_inval, (Datum) 0);
#if PGB_HAS_RESERVED_CONNECTIONS_ROLE
	CacheRegisterSyscacheCallback(AUTHMEMMEMROLE, pgb_role_cache_inval, (Datum) 0);
	CacheRegisterSyscacheCallback(AUTHMEMROLEMEM, pgb_role_cache_inval, (Datum) 0);
#endif

	pgb_backend_init_done = true;
}

/*
 * Hard-exempt superusers and (PG 16+) members of pg_use_reserved_connections
 * so administrative recovery sessions can never be locked out.
 * Cached per role OID and invalidated via syscache callbacks for zero
 * steady-state overhead.
 */
static bool
pgb_is_exempt_role(Oid role_oid)
{
	bool exempt;

	if (pgb_exempt_cache_valid && pgb_exempt_role_oid == role_oid)
		return pgb_exempt_cached_val;

	exempt = superuser();
#if PGB_HAS_RESERVED_CONNECTIONS_ROLE
	if (!exempt)
		exempt = has_privs_of_role(role_oid, ROLE_PG_USE_RESERVED_CONNECTIONS);
#endif

	pgb_exempt_role_oid = role_oid;
	pgb_exempt_cached_val = exempt;
	pgb_exempt_cache_valid = true;
	return exempt;
}

static uint64_t
pgb_monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0ULL;
	return ((uint64_t) ts.tv_sec * PGB_NS_PER_SEC) + (uint64_t) ts.tv_nsec;
}

/*
 * Lock-free 1-second fixed-window rate limiter for server rejection logs
 * (at most PGB_MAX_REJECT_LOGS_PER_SEC lines/sec instance-wide).
 */
static bool
pgb_should_log_reject(uint64_t now_ns)
{
	uint64_t sec;
	uint64_t prev_sec;
	uint32_t count;

	if (!pgb_log_rejects || pgb_shmem == NULL)
		return false;

	if (now_ns == 0ULL)
		now_ns = pgb_monotonic_ns();
	sec = now_ns / PGB_NS_PER_SEC;

	prev_sec = pgb_atomic_load_relaxed_u64(&pgb_shmem->last_log_window_sec);
	if (sec != prev_sec)
	{
		if (pgb_atomic_cas_u64(&pgb_shmem->last_log_window_sec, &prev_sec, sec))
		{
			pgb_atomic_store_relaxed_u32(&pgb_shmem->log_window_count, 1u);
			return true;
		}
	}

	if (pgb_atomic_load_relaxed_u32(&pgb_shmem->log_window_count) >=
		PGB_MAX_REJECT_LOGS_PER_SEC)
		return false;

	count = pgb_atomic_fetch_add_u32(&pgb_shmem->log_window_count, 1u);
	return count < PGB_MAX_REJECT_LOGS_PER_SEC;
}

static void
pgb_release_slot_entry(uint32_t slot_idx, uint64_t rule_gen)
{
	if (pgb_shmem == NULL || pgb_slots == NULL)
		return;
	if (slot_idx >= pgb_shmem->max_rules)
		return;

	(void) pgb_release(&pgb_slots[slot_idx], rule_gen);
}

static void
pgb_ledger_release_cb(uint32_t slot_idx, uint64_t rule_gen, void *ctx)
{
	(void) ctx;
	pgb_release_slot_entry(slot_idx, rule_gen);
}

static void
pgb_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	Oid                role_oid;
	PgbRuleKey         key;
	const PgbRuleSpec *spec = NULL;
	PgbAcquireResult   res;
	uint64_t           now_ns = 0ULL;
	volatile uint64_t  cookie = 0ULL;
	volatile bool      slot_pushed = false;
	int                attempt;

	/* Fast bypass: disabled, not preloaded, or zero active rules (< 5ns). */
	if (!pgb_enabled || pgb_shmem == NULL || pgb_slots == NULL ||
		pgb_atomic_load_relaxed_u32(&pgb_shmem->rule_count) == 0u)
	{
		if (prev_ExecutorStart)
			prev_ExecutorStart(queryDesc, eflags);
		else
			standard_ExecutorStart(queryDesc, eflags);
		return;
	}

	/* Safety exemptions: bootstrap, parallel workers, EXPLAIN-only, nested. */
	if (IsBootstrapProcessingMode() ||
		!IsTransactionState() ||
		IsParallelWorker() ||
		(eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0 ||
		pgb_nesting_level > 0)
	{
		if (prev_ExecutorStart)
			prev_ExecutorStart(queryDesc, eflags);
		else
			standard_ExecutorStart(queryDesc, eflags);
		return;
	}

	pgb_ensure_backend_init();

	role_oid = GetUserId();
	if (pgb_is_exempt_role(role_oid))
	{
		if (prev_ExecutorStart)
			prev_ExecutorStart(queryDesc, eflags);
		else
			standard_ExecutorStart(queryDesc, eflags);
		return;
	}

	key.query_id = (queryDesc->plannedstmt != NULL)
		? (int64_t) queryDesc->plannedstmt->queryId
		: 0;
	key.db_oid = (uint32_t) MyDatabaseId;
	key.role_oid = (uint32_t) role_oid;

	memset(&res, 0, sizeof(res));

	/*
	 * Match against backend-local snapshot (zero LWLock in steady state).
	 * Retry once with forced snapshot refresh if rule_gen raced with an
	 * active control-plane update; Fail-Open if still stale.
	 */
	for (attempt = 0; attempt < 2; attempt++)
	{
		PgbLocalSnapshot *snap;

		snap = pgb_snapshot_get(attempt > 0);
		if (snap == NULL)
			break;

		spec = pgb_match(snap, key);
		if (spec == NULL)
			break;

		now_ns = pgb_spec_needs_clock(spec) ? pgb_monotonic_ns() : 0ULL;
		res = pgb_try_acquire(&pgb_slots[spec->slot_idx],
							  spec,
							  pgb_global_shadow,
							  now_ns);
		if (!res.stale_gen)
			break;

		spec = NULL;
	}

	if (spec != NULL && !res.stale_gen)
	{
		if (res.decision == PGB_DECISION_REJECT)
		{
			if (res.slot_acquired)
				pgb_release_slot_entry(spec->slot_idx, spec->rule_gen);

			if (pgb_should_log_reject(now_ns))
			{
				ereport(LOG,
						(errmsg("pgbreaker: rejected query (rule_id=%u reason=%s query_id=%lld db_oid=%u role_oid=%u)",
								spec->rule_id,
								pgb_reason_str(res.reason),
								(long long) key.query_id,
								key.db_oid,
								key.role_oid)));
			}

			ereport(ERROR,
					(errcode(PGB_ERRCODE_REJECTED),
					 errmsg("pgbreaker: query rejected by circuit breaker"),
					 errdetail("pgbreaker rule_id=%u reason=%s query_id=%lld db_oid=%u role_oid=%u",
							   spec->rule_id,
							   pgb_reason_str(res.reason),
							   (long long) key.query_id,
							   key.db_oid,
							   key.role_oid)));
		}

		if (res.slot_acquired)
		{
			cookie = (uint64_t) (uintptr_t) queryDesc;
			if (!pgb_ledger_push_tagged(&pgb_ledger,
										spec->slot_idx,
										spec->rule_gen,
										(uint32_t) GetCurrentSubTransactionId(),
										cookie))
			{
				/* Ledger full (depth 32): release immediately to prevent leak. */
				pgb_release_slot_entry(spec->slot_idx, spec->rule_gen);
			}
			else
			{
				slot_pushed = true;
			}
		}
	}

	/*
	 * Track nesting across ExecutorStart in case InitPlan invokes nested hooks,
	 * and release any just-acquired slot immediately if ExecutorStart errors.
	 */
	pgb_nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorStart)
			prev_ExecutorStart(queryDesc, eflags);
		else
			standard_ExecutorStart(queryDesc, eflags);
	}
	PG_CATCH();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
		if (slot_pushed)
		{
			PgbLedgerEntry entry;

			if (pgb_ledger_pop_by_cookie(&pgb_ledger, cookie, &entry))
				pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
		}
		PG_RE_THROW();
	}
	PG_END_TRY();

	if (pgb_nesting_level > 0)
		pgb_nesting_level--;
}

#if PG_VERSION_NUM >= 180000
static void
pgb_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
#else
static void
pgb_ExecutorRun(QueryDesc *queryDesc,
				ScanDirection direction,
				uint64 count,
				bool execute_once)
#endif
{
	/* Zero-overhead passthrough when disabled or no rules exist. */
	if (!pgb_enabled || pgb_shmem == NULL ||
		pgb_atomic_load_relaxed_u32(&pgb_shmem->rule_count) == 0u)
	{
#if PG_VERSION_NUM >= 180000
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
#else
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count, execute_once);
		else
			standard_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
		return;
	}

	pgb_nesting_level++;
	PG_TRY();
	{
#if PG_VERSION_NUM >= 180000
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
#else
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count, execute_once);
		else
			standard_ExecutorRun(queryDesc, direction, count, execute_once);
#endif
	}
	PG_FINALLY();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
	}
	PG_END_TRY();
}

static void
pgb_ExecutorFinish(QueryDesc *queryDesc)
{
	/* Zero-overhead passthrough when disabled or no rules exist. */
	if (!pgb_enabled || pgb_shmem == NULL ||
		pgb_atomic_load_relaxed_u32(&pgb_shmem->rule_count) == 0u)
	{
		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);
		return;
	}

	pgb_nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);
	}
	PG_FINALLY();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
	}
	PG_END_TRY();
}

static void
pgb_ExecutorEnd(QueryDesc *queryDesc)
{
	volatile uint64_t cookie;

	/* Zero-overhead passthrough when this backend holds no slots. */
	if (pgb_ledger_is_empty(&pgb_ledger))
	{
		if (prev_ExecutorEnd)
			prev_ExecutorEnd(queryDesc);
		else
			standard_ExecutorEnd(queryDesc);
		return;
	}

	cookie = (uint64_t) (uintptr_t) queryDesc;

	PG_TRY();
	{
		if (prev_ExecutorEnd)
			prev_ExecutorEnd(queryDesc);
		else
			standard_ExecutorEnd(queryDesc);
	}
	PG_FINALLY();
	{
		PgbLedgerEntry entry;

		if (pgb_ledger_pop_by_cookie(&pgb_ledger, cookie, &entry))
			pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
	}
	PG_END_TRY();
}

static void
pgb_xact_callback(XactEvent event, void *arg)
{
	(void) arg;

	switch (event)
	{
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PREPARE:
			if (!pgb_ledger_is_empty(&pgb_ledger))
				(void) pgb_ledger_drain_all(&pgb_ledger,
											pgb_ledger_release_cb,
											NULL);
			pgb_nesting_level = 0;
			break;

		default:
			break;
	}
}

static void
pgb_subxact_callback(SubXactEvent event,
					 SubTransactionId mySubid,
					 SubTransactionId parentSubid,
					 void *arg)
{
	(void) arg;

	if (pgb_ledger_is_empty(&pgb_ledger))
		return;

	switch (event)
	{
		case SUBXACT_EVENT_ABORT_SUB:
			(void) pgb_ledger_drain_subxact(&pgb_ledger,
											(uint32_t) mySubid,
											pgb_ledger_release_cb,
											NULL);
			break;

		case SUBXACT_EVENT_COMMIT_SUB:
			pgb_ledger_reparent_subxact(&pgb_ledger,
										(uint32_t) mySubid,
										(uint32_t) parentSubid);
			break;

		default:
			break;
	}
}

static void
pgb_shmem_exit(int code, Datum arg)
{
	(void) code;
	(void) arg;

	if (!pgb_ledger_is_empty(&pgb_ledger))
		(void) pgb_ledger_drain_all(&pgb_ledger,
									pgb_ledger_release_cb,
									NULL);
	pgb_nesting_level = 0;
}
