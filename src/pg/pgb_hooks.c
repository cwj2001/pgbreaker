/*-------------------------------------------------------------------------
 *
 * pgb_hooks.c
 *    PostgreSQL module initialization, GUC definitions, lock-free executor
 *    hooks, portal cleanup hooks, emit_log_hook server-log suppression, and
 *    leak-proof transaction/subtransaction/exit callbacks.
 *
 * Warm hot-path budget:
 *   - ZERO LWLock acquisitions (snapshot refreshed only on rule_epoch change)
 *   - ZERO malloc/palloc and ZERO string operations
 *   - ZERO clock syscalls unless matched rule sets max_qps > 0 (or on reject
 *     when pgbreaker.log_rejects = on)
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_pg.h"

#include <time.h>

#include "access/parallel.h"
#include "access/xact.h"
#include "commands/portalcmds.h"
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
#include "tcop/pquery.h"
#include "utils/acl.h"
#include "utils/guc.h"
#include "utils/inval.h"
#include "utils/portal.h"
#include "utils/syscache.h"

#ifdef PG_MODULE_MAGIC_EXT
PG_MODULE_MAGIC_EXT(
	.name = "pgbreaker",
	.version = PGB_VERSION
);
#else
PG_MODULE_MAGIC;
#endif

/* Fixed per-backend table capacities (zero palloc on hot path). */
#define PGB_DEFERRED_QD_MAX  32u
#define PGB_PORTAL_HOOK_MAX  64u

typedef struct PgbPortalHook
{
	Portal     portal;
	QueryDesc *queryDesc;
	void     (*prev_cleanup)(Portal portal);
} PgbPortalHook;

/* -------------------------------------------------------------------------
 * GUC Backing Variables (4 GUCs total)
 * -------------------------------------------------------------------------
 */
bool pgb_enabled = true;
bool pgb_global_shadow = false;
int  pgb_max_rules = (int) PGB_DEFAULT_MAX_RULES;
bool pgb_log_rejects = false;

/* Chained executor and log hooks. */
static ExecutorStart_hook_type  prev_ExecutorStart = NULL;
static ExecutorRun_hook_type    prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type    prev_ExecutorEnd = NULL;
static emit_log_hook_type       prev_emit_log_hook = NULL;

/* Per-backend execution ledger, nesting counter, and role exemption cache. */
static PgbSlotLedger pgb_ledger;
static int           pgb_nesting_level = 0;
static bool          pgb_backend_init_done = false;
static Oid           pgb_exempt_role_oid = InvalidOid;
static bool          pgb_exempt_cached_val = false;
static uint64_t      pgb_exempt_inval_gen = 1ULL;
static uint64_t      pgb_exempt_cached_gen = 0ULL;

/*
 * Per-backend fixed tables for:
 *  - Portal cleanup chaining (guarantees slot release if MarkPortalFailed
 *    skips ExecutorEnd, e.g. backward fetch on a NO SCROLL cursor).
 *  - Deferred admission of cursors opened inside nested functions (refcursor)
 *    that later execute top-level FETCH at nesting depth 0.
 *  - Active PortalStart guard to prevent nested InitPlan queries from
 *    attaching to the outer portal being started.
 */
static PgbPortalHook pgb_portal_hooks[PGB_PORTAL_HOOK_MAX];
static uint32_t      pgb_portal_hook_count = 0u;
static QueryDesc    *pgb_deferred_qds[PGB_DEFERRED_QD_MAX];
static uint32_t      pgb_deferred_count = 0u;
static Portal        pgb_starting_portal = NULL;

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
static void pgb_portal_cleanup(Portal portal);
static bool pgb_is_hooks_filename(const char *filename);
static void pgb_emit_log_hook(ErrorData *edata);
static void pgb_xact_callback(XactEvent event, void *arg);
static void pgb_subxact_callback(SubXactEvent event,
								 SubTransactionId mySubid,
								 SubTransactionId parentSubid,
								 void *arg);
static void pgb_shmem_exit(int code, Datum arg);
static void pgb_role_cache_inval(Datum arg, int cacheid, uint32 hashvalue);
static void pgb_ensure_backend_init(void);
static bool pgb_is_exempt_role(Oid role_oid);
static bool pgb_monotonic_ns(uint64_t *out_ns);
static bool pgb_should_log_reject(bool clock_ok, uint64_t now_ns);
static void pgb_release_slot_entry(uint32_t slot_idx, uint64_t rule_gen);
static void pgb_ledger_release_cb(uint32_t slot_idx,
								  uint64_t rule_gen,
								  void *ctx);
static bool pgb_portal_owns_start(Portal portal);
static bool pgb_portal_hook_attach(Portal portal, QueryDesc *qd);
static void pgb_portal_hook_detach(Portal portal);
static void pgb_portal_hook_detach_by_qd(QueryDesc *qd);
static bool pgb_deferred_add(QueryDesc *qd);
static bool pgb_deferred_take(QueryDesc *qd);
static void pgb_deferred_remove(QueryDesc *qd);
static bool pgb_admit_query(QueryDesc *queryDesc, SubTransactionId subxid);

/*
 * Extension entry point invoked during shared_preload_libraries loading.
 * Explicit PGDLLEXPORT declaration preserves DLL export on PG 14/15 Windows.
 */
extern PGDLLEXPORT void _PG_init(void);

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

	prev_emit_log_hook = emit_log_hook;
	emit_log_hook = pgb_emit_log_hook;

	RegisterXactCallback(pgb_xact_callback, NULL);
	RegisterSubXactCallback(pgb_subxact_callback, NULL);
}

static bool
pgb_is_hooks_filename(const char *filename)
{
	static const char suffix[] = "pgb_hooks.c";
	const size_t      suffix_len = sizeof(suffix) - 1u;
	size_t            len;

	if (filename == NULL)
		return false;
	len = strlen(filename);
	if (len < suffix_len)
		return false;
	if (strcmp(filename + (len - suffix_len), suffix) != 0)
		return false;
	return len == suffix_len ||
		   filename[len - suffix_len - 1u] == '/' ||
		   filename[len - suffix_len - 1u] == '\\';
}

/*
 * Suppress server-log spam for pgbreaker 53P01 rejection ERRORs originating
 * from pgb_admit_query() while leaving client-visible ERROR/DETAIL and any
 * unrelated user/PL/pgSQL 53P01 errors intact. When pgbreaker.log_rejects = on,
 * rate-limited LOG entries (<= 10/sec) remain enabled at elevel == LOG.
 */
static void
pgb_emit_log_hook(ErrorData *edata)
{
	if (edata != NULL &&
		edata->elevel == ERROR &&
		edata->sqlerrcode == PGB_ERRCODE_REJECTED &&
		edata->funcname != NULL &&
		strcmp(edata->funcname, "pgb_admit_query") == 0 &&
		pgb_is_hooks_filename(edata->filename))
		edata->output_to_server = false;

	if (prev_emit_log_hook)
		prev_emit_log_hook(edata);
}

static void
pgb_role_cache_inval(Datum arg, int cacheid, uint32 hashvalue)
{
	(void) arg;
	(void) cacheid;
	(void) hashvalue;
	pgb_exempt_inval_gen++;
	if (pgb_exempt_inval_gen == 0ULL)
		pgb_exempt_inval_gen = 1ULL;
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
	pgb_exempt_cached_gen = 0ULL;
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
 * Hard-exempt effective superusers and (PG 16+) roles inheriting
 * pg_use_reserved_connections so administrative recovery sessions can never
 * be locked out. Cached per role OID with a monotonic invalidation generation
 * so mid-lookup syscache invalidations never commit a stale decision.
 */
static bool
pgb_is_exempt_role(Oid role_oid)
{
	uint64_t gen_before;
	bool     exempt;

	if (pgb_exempt_cached_gen == pgb_exempt_inval_gen &&
		pgb_exempt_role_oid == role_oid)
		return pgb_exempt_cached_val;

	gen_before = pgb_exempt_inval_gen;
	exempt = superuser();
#if PGB_HAS_RESERVED_CONNECTIONS_ROLE
	if (!exempt)
		exempt = has_privs_of_role(role_oid, ROLE_PG_USE_RESERVED_CONNECTIONS);
#endif

	if (pgb_exempt_inval_gen == gen_before)
	{
		pgb_exempt_role_oid = role_oid;
		pgb_exempt_cached_val = exempt;
		pgb_exempt_cached_gen = gen_before;
	}
	return exempt;
}

static bool
pgb_monotonic_ns(uint64_t *out_ns)
{
#ifdef WIN32
	LARGE_INTEGER freq;
	LARGE_INTEGER counter;
	uint64_t      qpc;
	uint64_t      hz;
	uint64_t      secs;
	uint64_t      rem;

	if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 ||
		!QueryPerformanceCounter(&counter) || counter.QuadPart < 0)
	{
		*out_ns = 0ULL;
		return false;
	}

	qpc = (uint64_t) counter.QuadPart;
	hz = (uint64_t) freq.QuadPart;
	secs = qpc / hz;
	rem = qpc % hz;
	{
		uint64_t frac;

		if (rem <= UINT64_MAX / PGB_NS_PER_SEC)
			frac = (rem * PGB_NS_PER_SEC) / hz;
		else
			frac = (uint64_t) (((double) rem * (double) PGB_NS_PER_SEC) /
							   (double) hz);

		if (secs > (UINT64_MAX - frac) / PGB_NS_PER_SEC)
		{
			*out_ns = 0ULL;
			return false;
		}
		*out_ns = (secs * PGB_NS_PER_SEC) + frac;
	}
	return true;
#else
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 ||
		ts.tv_sec < 0 ||
		ts.tv_nsec < 0 ||
		(uint64_t) ts.tv_sec > (UINT64_MAX - (uint64_t) ts.tv_nsec) / PGB_NS_PER_SEC)
	{
		*out_ns = 0ULL;
		return false;
	}

	*out_ns = ((uint64_t) ts.tv_sec * PGB_NS_PER_SEC) + (uint64_t) ts.tv_nsec;
	return true;
#endif
}

/*
 * Lock-free monotonic 1-second rate limiter for server rejection logs
 * (at most PGB_MAX_REJECT_LOGS_PER_SEC lines/sec instance-wide).
 */
static bool
pgb_should_log_reject(bool clock_ok, uint64_t now_ns)
{
	if (!pgb_log_rejects || pgb_shmem == NULL)
		return false;

	if (!clock_ok)
		clock_ok = pgb_monotonic_ns(&now_ns);
	if (!clock_ok)
		return false;

	return pgb_log_rate_allow(&pgb_shmem->log_window_state,
							  now_ns / PGB_NS_PER_SEC,
							  PGB_MAX_REJECT_LOGS_PER_SEC);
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

/*
 * Return true iff `portal` is a PORTAL_ONE_SELECT portal currently inside
 * PortalStart() invoking ExecutorStart() for its own QueryDesc.
 * (PortalStart sets ActivePortal = portal before ExecutorStart, and sets
 * portal->queryDesc = queryDesc immediately after ExecutorStart returns.)
 */
static bool
pgb_portal_owns_start(Portal portal)
{
	return portal != NULL &&
		   portal != pgb_starting_portal &&
		   portal->strategy == PORTAL_ONE_SELECT &&
		   portal->status == PORTAL_DEFINED &&
		   portal->queryDesc == NULL;
}

static bool
pgb_portal_hook_attach(Portal portal, QueryDesc *qd)
{
	uint32_t i;

	if (portal == NULL || qd == NULL)
		return false;

	for (i = 0u; i < pgb_portal_hook_count; i++)
	{
		if (pgb_portal_hooks[i].portal == portal)
		{
			pgb_portal_hooks[i].queryDesc = qd;
			return true;
		}
	}

	if (pgb_portal_hook_count >= PGB_PORTAL_HOOK_MAX)
		return false;

	pgb_portal_hooks[pgb_portal_hook_count].portal = portal;
	pgb_portal_hooks[pgb_portal_hook_count].queryDesc = qd;
	pgb_portal_hooks[pgb_portal_hook_count].prev_cleanup = portal->cleanup;
	portal->cleanup = pgb_portal_cleanup;
	pgb_portal_hook_count++;
	return true;
}

static void
pgb_portal_hook_detach(Portal portal)
{
	uint32_t i;

	if (portal == NULL || pgb_portal_hook_count == 0u)
		return;

	for (i = pgb_portal_hook_count; i > 0u; i--)
	{
		uint32_t pos = i - 1u;

		if (pgb_portal_hooks[pos].portal == portal)
		{
			void (*prev_fn)(Portal) = pgb_portal_hooks[pos].prev_cleanup;
			uint32_t j;

			for (j = pos + 1u; j < pgb_portal_hook_count; j++)
				pgb_portal_hooks[j - 1u] = pgb_portal_hooks[j];
			pgb_portal_hook_count--;

			if (portal->cleanup == pgb_portal_cleanup)
				portal->cleanup = prev_fn;
			return;
		}
	}
}

static void
pgb_portal_hook_detach_by_qd(QueryDesc *qd)
{
	uint32_t i;

	if (qd == NULL || pgb_portal_hook_count == 0u)
		return;

	for (i = pgb_portal_hook_count; i > 0u; i--)
	{
		uint32_t pos = i - 1u;

		if (pgb_portal_hooks[pos].queryDesc == qd)
		{
			Portal portal = pgb_portal_hooks[pos].portal;
			void (*prev_fn)(Portal) = pgb_portal_hooks[pos].prev_cleanup;
			uint32_t j;

			for (j = pos + 1u; j < pgb_portal_hook_count; j++)
				pgb_portal_hooks[j - 1u] = pgb_portal_hooks[j];
			pgb_portal_hook_count--;

			if (portal != NULL && portal->cleanup == pgb_portal_cleanup)
				portal->cleanup = prev_fn;
			return;
		}
	}
}

static bool
pgb_deferred_add(QueryDesc *qd)
{
	uint32_t i;

	if (qd == NULL)
		return false;

	for (i = 0u; i < pgb_deferred_count; i++)
	{
		if (pgb_deferred_qds[i] == qd)
			return true;
	}

	if (pgb_deferred_count >= PGB_DEFERRED_QD_MAX)
		return false;

	pgb_deferred_qds[pgb_deferred_count++] = qd;
	return true;
}

static bool
pgb_deferred_take(QueryDesc *qd)
{
	uint32_t i;

	if (qd == NULL || pgb_deferred_count == 0u)
		return false;

	for (i = pgb_deferred_count; i > 0u; i--)
	{
		uint32_t pos = i - 1u;

		if (pgb_deferred_qds[pos] == qd)
		{
			uint32_t j;

			for (j = pos + 1u; j < pgb_deferred_count; j++)
				pgb_deferred_qds[j - 1u] = pgb_deferred_qds[j];
			pgb_deferred_count--;
			return true;
		}
	}
	return false;
}

static void
pgb_deferred_remove(QueryDesc *qd)
{
	(void) pgb_deferred_take(qd);
}

/*
 * Chained portal cleanup hook: guarantees slot release and deferred-table
 * cleanup even when MarkPortalFailed() runs PortalCleanup() on a failed
 * portal whose status == PORTAL_FAILED causes PortalCleanup to skip
 * ExecutorEnd (e.g. backward fetch on a NO SCROLL cursor).
 */
static void
pgb_portal_cleanup(Portal portal)
{
	void     (*volatile prev_cleanup)(Portal) = PortalCleanup;
	QueryDesc *saved_qd = NULL;
	QueryDesc *volatile qd;
	uint32_t   i;

	for (i = pgb_portal_hook_count; i > 0u; i--)
	{
		uint32_t pos = i - 1u;

		if (pgb_portal_hooks[pos].portal == portal)
		{
			uint32_t j;

			prev_cleanup = pgb_portal_hooks[pos].prev_cleanup;
			saved_qd = pgb_portal_hooks[pos].queryDesc;
			for (j = pos + 1u; j < pgb_portal_hook_count; j++)
				pgb_portal_hooks[j - 1u] = pgb_portal_hooks[j];
			pgb_portal_hook_count--;

			if (portal != NULL && portal->cleanup == pgb_portal_cleanup)
				portal->cleanup = prev_cleanup;
			break;
		}
	}

	qd = (portal != NULL && portal->queryDesc != NULL)
		? portal->queryDesc
		: saved_qd;

	PG_TRY();
	{
		if (prev_cleanup != NULL)
			prev_cleanup(portal);
	}
	PG_CATCH();
	{
		if (qd != NULL)
		{
			pgb_deferred_remove(qd);
			if (!pgb_ledger_is_empty(&pgb_ledger))
			{
				PgbLedgerEntry entry;

				if (pgb_ledger_pop_by_cookie(&pgb_ledger,
											 (uint64_t) (uintptr_t) qd,
											 &entry))
					pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
			}
		}
		PG_RE_THROW();
	}
	PG_END_TRY();

	if (qd != NULL)
	{
		pgb_deferred_remove(qd);
		if (!pgb_ledger_is_empty(&pgb_ledger))
		{
			PgbLedgerEntry entry;

			if (pgb_ledger_pop_by_cookie(&pgb_ledger,
										 (uint64_t) (uintptr_t) qd,
										 &entry))
				pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
		}
	}
}

/*
 * Evaluate rules for a top-level query and acquire a concurrency lease if
 * applicable. Returns true iff a lease was pushed onto pgb_ledger.
 */
static bool
pgb_admit_query(QueryDesc *queryDesc, SubTransactionId subxid)
{
	Oid                role_oid;
	PgbRuleKey         key;
	const PgbRuleSpec *spec = NULL;
	PgbAcquireResult   res;
	bool               clock_ok = false;
	uint64_t           now_ns = 0ULL;
	int                attempt;

	if (!pgb_enabled ||
		pgb_shmem == NULL ||
		pgb_slots == NULL ||
		pgb_atomic_load_relaxed_u32(&pgb_shmem->rule_count) == 0u ||
		IsBootstrapProcessingMode() ||
		!IsTransactionState() ||
		IsParallelWorker())
		return false;

	pgb_ensure_backend_init();

	role_oid = GetUserId();
	if (pgb_is_exempt_role(role_oid))
		return false;

	key.query_id = (queryDesc->plannedstmt != NULL)
		? (int64_t) queryDesc->plannedstmt->queryId
		: 0;
	key.db_oid = (uint32_t) MyDatabaseId;
	key.role_oid = (uint32_t) role_oid;

	memset(&res, 0, sizeof(res));

	/*
	 * Match against backend-local snapshot (zero LWLock in warm steady state).
	 * Retry once with forced refresh if slot retirement raced with evaluation;
	 * Fail-Open if still stale.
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

		if (pgb_spec_needs_clock(spec))
			clock_ok = pgb_monotonic_ns(&now_ns);
		else
		{
			clock_ok = false;
			now_ns = 0ULL;
		}

		res = pgb_try_acquire(&pgb_slots[spec->slot_idx],
							  spec,
							  pgb_global_shadow,
							  clock_ok,
							  now_ns,
							  pgb_ledger_is_full(&pgb_ledger));
		if (!res.stale_gen)
			break;

		spec = NULL;
	}

	if (spec == NULL || res.stale_gen)
		return false;

	if (res.decision == PGB_DECISION_REJECT)
	{
		if (res.slot_acquired)
			pgb_release_slot_entry(spec->slot_idx, spec->rule_gen);

		if (pgb_should_log_reject(clock_ok, now_ns))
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
		uint64_t cookie = (uint64_t) (uintptr_t) queryDesc;

		if (!pgb_ledger_push_tagged(&pgb_ledger,
									spec->slot_idx,
									spec->rule_gen,
									(uint32_t) subxid,
									cookie))
		{
			/* Defensive guard: release immediately if ledger full. */
			pgb_release_slot_entry(spec->slot_idx, spec->rule_gen);
			return false;
		}
		return true;
	}

	return false;
}

static void
pgb_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	volatile uint64_t cookie = (uint64_t) (uintptr_t) queryDesc;
	volatile bool     slot_pushed = false;
	volatile bool     deferred_added = false;
	volatile bool     portal_hooked = false;
	Portal volatile   save_starting_portal = pgb_starting_portal;
	bool              owns_portal_start;
	bool              is_nested;

	owns_portal_start = pgb_portal_owns_start(ActivePortal);

	/*
	 * Treat both hook-tracked recursion and SPI SQL running inside an active
	 * cursor's ExecutorRewind (ActivePortal->queryDesc != NULL && != queryDesc)
	 * as nested execution so a cursor cannot self-lock against its own slot.
	 */
	is_nested = (pgb_nesting_level > 0) ||
		(ActivePortal != NULL &&
		 ActivePortal->queryDesc != NULL &&
		 ActivePortal->queryDesc != queryDesc);

	if ((eflags & EXEC_FLAG_EXPLAIN_ONLY) == 0 &&
		!IsBootstrapProcessingMode() &&
		IsTransactionState() &&
		!IsParallelWorker())
	{
		if (!is_nested)
		{
			SubTransactionId subxid;

			subxid = (owns_portal_start &&
					  ActivePortal->createSubid != InvalidSubTransactionId)
				? ActivePortal->createSubid
				: GetCurrentSubTransactionId();

			if (pgb_admit_query(queryDesc, subxid))
			{
				if (owns_portal_start)
				{
					portal_hooked = pgb_portal_hook_attach(ActivePortal,
														   queryDesc);
					if (!portal_hooked)
					{
						PgbLedgerEntry entry;

						if (pgb_ledger_pop_by_cookie(&pgb_ledger,
													 cookie,
													 &entry))
							pgb_release_slot_entry(entry.slot_idx,
												   entry.rule_gen);
						ereport(ERROR,
								(errcode(PGB_ERRCODE_REJECTED),
								 errmsg("pgbreaker: portal cleanup hook table exhausted")));
					}
				}
				slot_pushed = true;
			}
		}
		else if (owns_portal_start)
		{
			/*
			 * Cursor portal opened inside a nested function (e.g. returned
			 * refcursor): defer admission until its first top-level FETCH.
			 * Fail closed on deferred table overflow in active enforce mode
			 * so hard trips cannot be bypassed by opening >32 nested cursors.
			 */
			if (pgb_deferred_add(queryDesc))
			{
				deferred_added = true;
				portal_hooked = pgb_portal_hook_attach(ActivePortal, queryDesc);
			}
			else if (pgb_enabled &&
					 pgb_shmem != NULL &&
					 pgb_slots != NULL &&
					 pgb_atomic_load_relaxed_u32(&pgb_shmem->rule_count) > 0u &&
					 !pgb_global_shadow)
			{
				pgb_ensure_backend_init();
				if (!pgb_is_exempt_role(GetUserId()))
					ereport(ERROR,
							(errcode(PGB_ERRCODE_REJECTED),
							 errmsg("pgbreaker: too many open deferred cursors")));
			}
		}
	}

	/*
	 * Track nesting unconditionally across ExecutorStart, protect ActivePortal
	 * from nested InitPlan queries, and immediately clean up any just-acquired
	 * slot / portal hook if ExecutorStart throws an ERROR.
	 */
	if (owns_portal_start)
		pgb_starting_portal = ActivePortal;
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
		pgb_starting_portal = save_starting_portal;
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
		if (portal_hooked)
			pgb_portal_hook_detach_by_qd(queryDesc);
		if (deferred_added)
			pgb_deferred_remove(queryDesc);
		if (slot_pushed)
		{
			PgbLedgerEntry entry;

			if (pgb_ledger_pop_by_cookie(&pgb_ledger, cookie, &entry))
				pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
		}
		PG_RE_THROW();
	}
	PG_END_TRY();

	pgb_starting_portal = save_starting_portal;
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
	volatile uint64_t cookie = (uint64_t) (uintptr_t) queryDesc;

	/*
	 * Deferred admission for returned refcursors opened inside a function:
	 * admit once on first top-level FETCH (zero overhead when count == 0).
	 */
	if (pgb_deferred_count > 0u &&
		pgb_nesting_level == 0 &&
		pgb_deferred_take(queryDesc))
	{
		SubTransactionId subxid;
		bool             portal_match;
		bool             leased;

		portal_match = (ActivePortal != NULL &&
						ActivePortal->queryDesc == queryDesc);
		subxid = (portal_match &&
				  ActivePortal->createSubid != InvalidSubTransactionId)
			? ActivePortal->createSubid
			: GetCurrentSubTransactionId();

		leased = pgb_admit_query(queryDesc, subxid);
		if (leased)
		{
			if (portal_match && !pgb_portal_hook_attach(ActivePortal, queryDesc))
			{
				PgbLedgerEntry entry;

				if (pgb_ledger_pop_by_cookie(&pgb_ledger, cookie, &entry))
					pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
				ereport(ERROR,
						(errcode(PGB_ERRCODE_REJECTED),
						 errmsg("pgbreaker: portal cleanup hook table exhausted")));
			}
		}
		else if (portal_match)
		{
			/* No concurrency lease acquired: release portal hook immediately. */
			pgb_portal_hook_detach(ActivePortal);
		}
		else
		{
			pgb_portal_hook_detach_by_qd(queryDesc);
		}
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
	PG_CATCH();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
		if (!pgb_ledger_is_empty(&pgb_ledger))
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

static void
pgb_ExecutorFinish(QueryDesc *queryDesc)
{
	volatile uint64_t cookie = (uint64_t) (uintptr_t) queryDesc;

	pgb_nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);
	}
	PG_CATCH();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
		if (!pgb_ledger_is_empty(&pgb_ledger))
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

static void
pgb_ExecutorEnd(QueryDesc *queryDesc)
{
	volatile uint64_t cookie = (uint64_t) (uintptr_t) queryDesc;

	pgb_nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorEnd)
			prev_ExecutorEnd(queryDesc);
		else
			standard_ExecutorEnd(queryDesc);
	}
	PG_CATCH();
	{
		if (pgb_nesting_level > 0)
			pgb_nesting_level--;
		pgb_deferred_remove(queryDesc);
		pgb_portal_hook_detach_by_qd(queryDesc);
		if (!pgb_ledger_is_empty(&pgb_ledger))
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
	pgb_deferred_remove(queryDesc);
	pgb_portal_hook_detach_by_qd(queryDesc);
	if (!pgb_ledger_is_empty(&pgb_ledger))
	{
		PgbLedgerEntry entry;

		if (pgb_ledger_pop_by_cookie(&pgb_ledger, cookie, &entry))
			pgb_release_slot_entry(entry.slot_idx, entry.rule_gen);
	}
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
			pgb_deferred_count = 0u;
			pgb_nesting_level = 0;
			pgb_starting_portal = NULL;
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
	pgb_deferred_count = 0u;
	pgb_portal_hook_count = 0u;
	pgb_nesting_level = 0;
	pgb_starting_portal = NULL;
}
