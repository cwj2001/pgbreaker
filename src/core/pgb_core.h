/*-------------------------------------------------------------------------
 *
 * pgb_core.h
 *    Zero-postgres.h-dependency core engine interface for pgbreaker.
 *
 * Provides four lock-free / zero-malloc primitives:
 *   1. Rule key & cacheline-separated rule slot (`PgbRuleKey`, `PgbRuleSlot`)
 *   2. Backend-local read-only snapshot & deterministic O(1) matcher
 *      (`PgbLocalSnapshot`, `pgb_snapshot_*`, `pgb_match`)
 *   3. Lock-free CAS concurrency & GCRA QPS limiter
 *      (`pgb_try_acquire`, `pgb_release`)
 *   4. Fixed-depth per-backend slot ledger for leak-free unwinding
 *      (`PgbSlotLedger`, `pgb_ledger_*`)
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGB_CORE_H
#define PGB_CORE_H

/* Must come first so -DPGB_USE_PG_ATOMICS includes postgres.h first. */
#include "pgb_atomic.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Limits and Constants
 * -------------------------------------------------------------------------
 */
#define PGB_MIN_RULES                16u
#define PGB_DEFAULT_MAX_RULES        1024u
#define PGB_MAX_RULES_LIMIT          16384u
#define PGB_LEDGER_MAX_DEPTH         32u

#define PGB_UNLIMITED                (-1)
#define PGB_NS_PER_SEC               1000000000ULL
#define PGB_GCRA_MAX_QPS             1000000000
#define PGB_GCRA_BACKWARD_HEAL_NS    (60ULL * PGB_NS_PER_SEC)

/* -------------------------------------------------------------------------
 * Rule Key (16 bytes, pure integer; 0 = wildcard)
 * -------------------------------------------------------------------------
 */
typedef struct PgbRuleKey
{
	int64_t  query_id;  /* PG compute_query_id (0 = wildcard) */
	uint32_t db_oid;    /* PG MyDatabaseId     (0 = wildcard) */
	uint32_t role_oid;  /* PG GetUserId()      (0 = wildcard) */
} PgbRuleKey;

static inline bool
pgb_key_equal(PgbRuleKey a, PgbRuleKey b)
{
	return a.query_id == b.query_id &&
		   a.db_oid == b.db_oid &&
		   a.role_oid == b.role_oid;
}

/*
 * Pattern precedence index (0 = highest specificity, 7 = catch-all):
 *   0: (q, d, r)
 *   1: (q, d, 0)
 *   2: (q, 0, r)
 *   3: (q, 0, 0)
 *   4: (0, d, r)
 *   5: (0, d, 0)
 *   6: (0, 0, r)
 *   7: (0, 0, 0)
 */
static inline uint8_t
pgb_key_pattern(PgbRuleKey k)
{
	uint8_t p = 0u;

	if (k.query_id == 0)
		p |= 4u;
	if (k.db_oid == 0u)
		p |= 2u;
	if (k.role_oid == 0u)
		p |= 1u;
	return p;
}

/*
 * Effective GCRA burst tolerance (>= 1).
 * If caller supplies burst <= 0, defaults to max(1, max_qps / 10).
 */
static inline int32_t
pgb_effective_burst(int32_t max_qps, int32_t burst)
{
	int32_t def;

	if (burst > 0)
		return burst;
	if (max_qps <= 0)
		return 1;
	def = max_qps / 10;
	return (def > 1) ? def : 1;
}

/* -------------------------------------------------------------------------
 * Shared Memory Rule Slot (2 cachelines = 128 bytes; zero false sharing)
 * -------------------------------------------------------------------------
 */
typedef struct PgbRuleSlot
{
	/*
	 * Cacheline 0: read-mostly control-plane metadata.
	 * Mutated only under control-plane write lock; rule_gen is atomic so
	 * hot-path operations can validate slot generation lock-free.
	 */
	pgb_atomic_u64 rule_gen;        /* monotonic slot generation (>= 1 active) */
	PgbRuleKey     key;
	uint32_t       rule_id;
	int32_t        max_concurrency; /* -1=unlimited, 0=trip, >0=max concurrent */
	int32_t        max_qps;         /* -1=unlimited, >0=max QPS */
	int32_t        burst;           /* <=0 => default max(1, max_qps/10) */
	bool           shadow;          /* true = observe/count only */
	bool           in_use;          /* true = slot holds an active rule */

	/*
	 * Cacheline 1: hot-path lock-free atomics.
	 *
	 * active_state packs ((uint64_t)(uint32_t)rule_gen << 32) | active_count,
	 * ensuring generation validation and concurrency inc/dec happen in a single
	 * atomic CAS without ABA leaks or uint32 underflow.
	 */
	PGB_ALIGNAS(PGB_CACHELINE_SIZE) pgb_atomic_u64 active_state;
	pgb_atomic_u64 gcra_tat_ns;
	pgb_atomic_u64 hits_total;
	pgb_atomic_u64 rejects_total;
	pgb_atomic_u64 shadows_total;
} PgbRuleSlot;

static inline uint64_t
pgb_pack_active_state(uint64_t rule_gen, uint32_t active_count)
{
	return ((uint64_t) ((uint32_t) rule_gen) << 32) | (uint64_t) active_count;
}

static inline uint32_t
pgb_unpack_active_gen_tag(uint64_t state)
{
	return (uint32_t) (state >> 32);
}

static inline uint32_t
pgb_unpack_active_count(uint64_t state)
{
	return (uint32_t) (state & 0xFFFFFFFFu);
}

static inline void
pgb_slot_init(PgbRuleSlot *slot)
{
	memset(slot, 0, sizeof(*slot));
	slot->max_concurrency = PGB_UNLIMITED;
	slot->max_qps = PGB_UNLIMITED;
	pgb_atomic_init_u64(&slot->rule_gen, 0ULL);
	pgb_atomic_init_u64(&slot->active_state, 0ULL);
	pgb_atomic_init_u64(&slot->gcra_tat_ns, 0ULL);
	pgb_atomic_init_u64(&slot->hits_total, 0ULL);
	pgb_atomic_init_u64(&slot->rejects_total, 0ULL);
	pgb_atomic_init_u64(&slot->shadows_total, 0ULL);
}

/*
 * Advance slot generation and atomically reset active_state to (next_gen, 0).
 * Must be called under control-plane write lock. Reserving low-32 tag == 0
 * guarantees an uninitialized slot never matches an active generation.
 */
static inline uint64_t
pgb_slot_bump_gen(PgbRuleSlot *slot)
{
	uint64_t next_gen;

	next_gen = pgb_atomic_load_relaxed_u64(&slot->rule_gen) + 1ULL;
	if ((uint32_t) next_gen == 0u)
		next_gen += 1ULL;

	/* Flip active_state tag first so no stale-gen CAS can succeed afterward. */
	pgb_atomic_store_release_u64(&slot->active_state,
								 pgb_pack_active_state(next_gen, 0u));
	pgb_atomic_store_release_u64(&slot->rule_gen, next_gen);
	pgb_atomic_store_relaxed_u64(&slot->gcra_tat_ns, 0ULL);
	return next_gen;
}

/*
 * Zero cumulative telemetry counters ONLY.
 * Safety invariant: NEVER modifies active_state (active_count), gcra_tat_ns,
 * or rule_gen.
 */
static inline void
pgb_slot_reset_stats(PgbRuleSlot *slot)
{
	pgb_atomic_store_relaxed_u64(&slot->hits_total, 0ULL);
	pgb_atomic_store_relaxed_u64(&slot->rejects_total, 0ULL);
	pgb_atomic_store_relaxed_u64(&slot->shadows_total, 0ULL);
}

static inline uint32_t
pgb_slot_active_count(PgbRuleSlot *slot)
{
	return pgb_unpack_active_count(
		pgb_atomic_load_acquire_u64(&slot->active_state));
}

static inline uint64_t
pgb_slot_rule_gen(PgbRuleSlot *slot)
{
	return pgb_atomic_load_acquire_u64(&slot->rule_gen);
}

static inline uint64_t
pgb_slot_hits(PgbRuleSlot *slot)
{
	return pgb_atomic_load_relaxed_u64(&slot->hits_total);
}

static inline uint64_t
pgb_slot_rejects(PgbRuleSlot *slot)
{
	return pgb_atomic_load_relaxed_u64(&slot->rejects_total);
}

static inline uint64_t
pgb_slot_shadows(PgbRuleSlot *slot)
{
	return pgb_atomic_load_relaxed_u64(&slot->shadows_total);
}

/* -------------------------------------------------------------------------
 * Backend-Local Read-Only Snapshot & Deterministic O(1) Matcher
 * -------------------------------------------------------------------------
 */
typedef struct PgbRuleSpec
{
	PgbRuleKey key;
	uint64_t   rule_gen;
	uint32_t   slot_idx;
	uint32_t   rule_id;
	int32_t    max_concurrency;
	int32_t    max_qps;
	int32_t    burst;
	bool       shadow;
} PgbRuleSpec;

typedef struct PgbLocalSnapshot
{
	uint64_t     cached_epoch;
	uint32_t     max_rules;
	uint32_t     rule_count;
	uint32_t     bucket_cap;   /* power of 2 >= 2 * max_rules */
	uint32_t     bucket_mask;  /* bucket_cap - 1 */
	uint8_t      present_mask; /* bit p set iff >= 1 rule has pattern p */
	PgbRuleSpec *entries;      /* caller-owned array[max_rules] */
	int32_t     *buckets;      /* caller-owned array[bucket_cap], -1 = empty */
} PgbLocalSnapshot;

static inline bool
pgb_spec_needs_clock(const PgbRuleSpec *spec)
{
	return spec != NULL && spec->max_qps > 0;
}

/* Compute exact caller-buffer size (bytes) needed by pgb_snapshot_init(). */
size_t pgb_snapshot_required_bytes(uint32_t max_rules);

/* Bind caller-owned zero-malloc storage to `snap`. Returns false on bad args. */
bool pgb_snapshot_init(PgbLocalSnapshot *snap,
					   void *buf,
					   size_t buf_size,
					   uint32_t max_rules);

/*
 * Rebuild backend-local snapshot from shared `slots[0..slot_count-1]`.
 * Zero malloc, zero string ops. Caller should hold shared read lock during
 * rebuild (only triggered on rare rule_epoch changes).
 */
void pgb_snapshot_rebuild(PgbLocalSnapshot *snap,
						  PgbRuleSlot *slots,
						  uint32_t slot_count,
						  uint64_t epoch);

/*
 * Deterministic O(1) lookup across the 8 precedence patterns, skipping any
 * absent pattern via `present_mask`. Returns pointer into `snap->entries`
 * (valid until next rebuild) or NULL if no rule matches.
 */
const PgbRuleSpec *pgb_match(const PgbLocalSnapshot *snap, PgbRuleKey key);

/* -------------------------------------------------------------------------
 * Lock-Free Concurrency & GCRA QPS Limiter
 * -------------------------------------------------------------------------
 */
typedef enum PgbDecision
{
	PGB_DECISION_ALLOW = 0,
	PGB_DECISION_REJECT = 1,
	PGB_DECISION_SHADOW = 2
} PgbDecision;

typedef enum PgbReason
{
	PGB_REASON_NONE = 0,
	PGB_REASON_CONCURRENCY = 1,
	PGB_REASON_QPS = 2
} PgbReason;

typedef struct PgbAcquireResult
{
	PgbDecision decision;
	PgbReason   reason;
	bool        slot_acquired; /* true => caller MUST push ledger & release */
	bool        stale_gen;     /* true => slot generation changed since snap */
} PgbAcquireResult;

/*
 * Lock-free acquire for a matched rule slot.
 * `now_ns` is ONLY read when `spec->max_qps > 0`; callers may pass 0 for pure
 * concurrency/trip rules without issuing any clock syscall.
 */
PgbAcquireResult pgb_try_acquire(PgbRuleSlot *slot,
								 const PgbRuleSpec *spec,
								 bool global_shadow,
								 uint64_t now_ns);

/*
 * Lock-free saturating release validated against `expected_gen`.
 * Returns true if active_count was decremented, false if generation mismatched
 * or active_count was already 0 (never underflows uint32).
 */
bool pgb_release(PgbRuleSlot *slot, uint64_t expected_gen);

/* Stable ASCII reason string: "none", "concurrency_limit", or "qps_limit". */
const char *pgb_reason_str(PgbReason reason);

/* -------------------------------------------------------------------------
 * Fixed-Depth Backend Slot Ledger (32 entries, zero malloc)
 * -------------------------------------------------------------------------
 */
typedef struct PgbLedgerEntry
{
	uint32_t slot_idx;
	uint64_t rule_gen;
	uint32_t subxid;
	uint64_t cookie;
} PgbLedgerEntry;

typedef struct PgbSlotLedger
{
	uint32_t       depth;
	uint32_t       overflow_count;
	PgbLedgerEntry entries[PGB_LEDGER_MAX_DEPTH];
} PgbSlotLedger;

typedef void (*PgbLedgerReleaseFn)(uint32_t slot_idx,
								   uint64_t rule_gen,
								   void *ctx);

static inline uint32_t
pgb_ledger_depth(const PgbSlotLedger *ledger)
{
	return (ledger != NULL) ? ledger->depth : 0u;
}

static inline bool
pgb_ledger_is_empty(const PgbSlotLedger *ledger)
{
	return ledger == NULL || ledger->depth == 0u;
}

static inline bool
pgb_ledger_is_full(const PgbSlotLedger *ledger)
{
	return ledger == NULL || ledger->depth >= PGB_LEDGER_MAX_DEPTH;
}

void     pgb_ledger_init(PgbSlotLedger *ledger);

/* Push entry (cookie=0). Returns false on overflow without mutating stack. */
bool     pgb_ledger_push(PgbSlotLedger *ledger,
						 uint32_t slot_idx,
						 uint64_t rule_gen,
						 uint32_t subxid);

/* Push entry with caller cookie (e.g. (uint64_t)(uintptr_t)queryDesc). */
bool     pgb_ledger_push_tagged(PgbSlotLedger *ledger,
								uint32_t slot_idx,
								uint64_t rule_gen,
								uint32_t subxid,
								uint64_t cookie);

/* LIFO pop of topmost entry. Returns false if empty. */
bool     pgb_ledger_pop(PgbSlotLedger *ledger, PgbLedgerEntry *out);

/* Pop topmost entry matching `cookie` (O(1) on LIFO, safe for out-of-order cursors). */
bool     pgb_ledger_pop_by_cookie(PgbSlotLedger *ledger,
								  uint64_t cookie,
								  PgbLedgerEntry *out);

/* Reparent entries from committed subxact to parent subxact (SUBXACT_EVENT_COMMIT_SUB). */
void     pgb_ledger_reparent_subxact(PgbSlotLedger *ledger,
									 uint32_t from_subxid,
									 uint32_t to_subxid);

/* Drain and release all entries belonging to `subxid` (LIFO order). */
uint32_t pgb_ledger_drain_subxact(PgbSlotLedger *ledger,
								  uint32_t subxid,
								  PgbLedgerReleaseFn release_fn,
								  void *ctx);

/* Drain and release all entries in LIFO order and reset depth to 0. */
uint32_t pgb_ledger_drain_all(PgbSlotLedger *ledger,
							  PgbLedgerReleaseFn release_fn,
							  void *ctx);

#endif /* PGB_CORE_H */
