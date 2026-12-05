/*-------------------------------------------------------------------------
 *
 * pgb_core.h
 *    Zero-postgres.h-dependency core engine interface for pgbreaker.
 *
 * Provides five lock-free / zero-malloc primitives:
 *   1. Rule key & cacheline-separated rule slot (`PgbRuleKey`, `PgbRuleSlot`)
 *      with quiescent-slot evaluation pinning (`eval_state`)
 *   2. Backend-local read-only snapshot & deterministic expected O(1) matcher
 *      (`PgbLocalSnapshot`, `pgb_snapshot_*`, `pgb_match`)
 *   3. Lock-free single-word atomic CAS concurrency & GCRA QPS limiter
 *      (`pgb_try_acquire`, `pgb_release`)
 *   4. Fixed-depth per-backend slot ledger for leak-free unwinding
 *      (`PgbSlotLedger`, `pgb_ledger_*`)
 *   5. Monotonic 1-second rejection log rate limiter (`pgb_log_rate_allow`)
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

/*
 * eval_state bit layout (64-bit atomic word):
 *   bits 63..32: low 32 bits of rule_gen (generation tag)
 *   bit  31:     PGB_EVAL_RETIRED_BIT (1 = retired/unallocated, 0 = active)
 *   bits 30..0:  active evaluator pin count (eval_pins)
 */
#define PGB_EVAL_RETIRED_BIT         (1ULL << 31)
#define PGB_EVAL_PIN_MASK            0x7FFFFFFFULL

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define PGB_STATIC_ASSERT(cond, name) _Static_assert((cond), #name)
#else
#define PGB_STATIC_ASSERT(cond, name) \
	typedef char pgb_static_assert_##name[(cond) ? 1 : -1]
#endif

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
 * Shared Memory Rule Slot (2 cachelines = 2 * PGB_CACHELINE_SIZE bytes)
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
	 * Cacheline 1: hot-path lock-free atomics (6 * 8 = 48 bytes <= 64 bytes).
	 *
	 * active_state packs ((uint64_t)(uint32_t)rule_gen << 32) | active_count,
	 * ensuring generation validation and concurrency inc/dec happen in a
	 * single-word atomic CAS update without uint32 underflow.
	 *
	 * eval_state pins evaluators (and pgb_release) across rule validation,
	 * concurrency, GCRA, and counter updates so a retired slot is never reused
	 * while any evaluator or releaser still holds a reference.
	 *
	 * Decision telemetry uses three mutually exclusive counters (allows_total,
	 * rejects_total, shadows_total); hits is derived as allows + rejects + shadows
	 * so hits >= rejects + shadows always holds even across reset_stats().
	 */
	PGB_ALIGNAS(PGB_CACHELINE_SIZE) pgb_atomic_u64 active_state;
	pgb_atomic_u64 eval_state;
	pgb_atomic_u64 gcra_tat_ns;
	pgb_atomic_u64 allows_total;
	pgb_atomic_u64 rejects_total;
	pgb_atomic_u64 shadows_total;
} PgbRuleSlot;

PGB_STATIC_ASSERT(offsetof(PgbRuleSlot, active_state) == PGB_CACHELINE_SIZE,
				  pgb_rule_slot_hot_cacheline_offset);
PGB_STATIC_ASSERT(sizeof(PgbRuleSlot) == 2u * PGB_CACHELINE_SIZE,
				  pgb_rule_slot_two_cachelines_size);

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

static inline uint64_t
pgb_pack_eval_state(uint64_t rule_gen, bool retired, uint32_t pins)
{
	return ((uint64_t) ((uint32_t) rule_gen) << 32) |
		   (retired ? PGB_EVAL_RETIRED_BIT : 0ULL) |
		   ((uint64_t) pins & PGB_EVAL_PIN_MASK);
}

static inline uint32_t
pgb_unpack_eval_gen_tag(uint64_t state)
{
	return (uint32_t) (state >> 32);
}

static inline bool
pgb_unpack_eval_retired(uint64_t state)
{
	return (state & PGB_EVAL_RETIRED_BIT) != 0ULL;
}

static inline uint32_t
pgb_unpack_eval_pins(uint64_t state)
{
	return (uint32_t) (state & PGB_EVAL_PIN_MASK);
}

static inline void
pgb_slot_init(PgbRuleSlot *slot)
{
	memset(slot, 0, sizeof(*slot));
	slot->max_concurrency = PGB_UNLIMITED;
	slot->max_qps = PGB_UNLIMITED;
	pgb_atomic_init_u64(&slot->rule_gen, 0ULL);
	pgb_atomic_init_u64(&slot->active_state, 0ULL);
	/* Initialize as retired with 0 pins so unused slots are immediately quiescent. */
	pgb_atomic_init_u64(&slot->eval_state, pgb_pack_eval_state(0ULL, true, 0u));
	pgb_atomic_init_u64(&slot->gcra_tat_ns, 0ULL);
	pgb_atomic_init_u64(&slot->allows_total, 0ULL);
	pgb_atomic_init_u64(&slot->rejects_total, 0ULL);
	pgb_atomic_init_u64(&slot->shadows_total, 0ULL);
}

/*
 * Zero cumulative telemetry counters ONLY.
 * Safety invariant: NEVER modifies active_state (active_count), eval_state,
 * gcra_tat_ns, or rule_gen.
 */
static inline void
pgb_slot_reset_stats(PgbRuleSlot *slot)
{
	pgb_atomic_store_relaxed_u64(&slot->allows_total, 0ULL);
	pgb_atomic_store_relaxed_u64(&slot->rejects_total, 0ULL);
	pgb_atomic_store_relaxed_u64(&slot->shadows_total, 0ULL);
}

/*
 * Retire an active rule slot under the control-plane write lock.
 *
 * Clears slot->in_use, sets PGB_EVAL_RETIRED_BIT on eval_state while preserving
 * active eval_pins so no new evaluators or releasers can pin the slot, and
 * advances rule_gen + active_state tag without wiping gcra_tat_ns or telemetry
 * counters while evaluators may still be pinned. Callers must wait for
 * pgb_slot_is_quiescent(slot) before calling pgb_slot_activate(slot) to reuse
 * this slot for a new rule.
 */
static inline uint64_t
pgb_slot_retire(PgbRuleSlot *slot)
{
	uint64_t cur_eval;
	uint64_t next_eval;
	uint64_t next_gen;

	slot->in_use = false;

	cur_eval = pgb_atomic_load_acquire_u64(&slot->eval_state);
	for (;;)
	{
		if (pgb_unpack_eval_retired(cur_eval))
			break;
		next_eval = cur_eval | PGB_EVAL_RETIRED_BIT;
		if (pgb_atomic_cas_u64(&slot->eval_state, &cur_eval, next_eval))
			break;
	}

	next_gen = pgb_atomic_load_relaxed_u64(&slot->rule_gen) + 1ULL;
	if ((uint32_t) next_gen == 0u)
		next_gen += 1ULL;

	/* Flip active_state tag first so no stale-gen concurrency CAS succeeds. */
	pgb_atomic_store_release_u64(&slot->active_state,
								 pgb_pack_active_state(next_gen, 0u));
	pgb_atomic_store_release_u64(&slot->rule_gen, next_gen);
	return next_gen;
}

/*
 * Return true iff the slot is retired and has zero pinned evaluators, meaning
 * no concurrent evaluator can write to gcra_tat_ns or telemetry counters and
 * the slot is safe to reuse via pgb_slot_activate().
 */
static inline bool
pgb_slot_is_quiescent(PgbRuleSlot *slot)
{
	uint64_t state;

	state = pgb_atomic_load_acquire_u64(&slot->eval_state);
	return pgb_unpack_eval_retired(state) && pgb_unpack_eval_pins(state) == 0u;
}

/*
 * Activate a quiescent rule slot under the control-plane write lock.
 *
 * Precondition: pgb_slot_is_quiescent(slot) is true and the caller has written
 * the new rule's metadata fields (rule_id, key, limits, shadow, in_use=true).
 * Advances rule_gen (avoiding low-32 tag == 0), resets gcra_tat_ns and stats,
 * publishes active_state = (next_gen, 0) and rule_gen = next_gen, and finally
 * publishes eval_state = (next_gen_tag, retired=0, pins=0).
 */
static inline uint64_t
pgb_slot_activate(PgbRuleSlot *slot)
{
	uint64_t next_gen;

	next_gen = pgb_atomic_load_relaxed_u64(&slot->rule_gen) + 1ULL;
	if ((uint32_t) next_gen == 0u)
		next_gen += 1ULL;

	pgb_atomic_store_relaxed_u64(&slot->gcra_tat_ns, 0ULL);
	pgb_slot_reset_stats(slot);
	pgb_atomic_store_release_u64(&slot->active_state,
								 pgb_pack_active_state(next_gen, 0u));
	pgb_atomic_store_release_u64(&slot->rule_gen, next_gen);
	pgb_atomic_store_release_u64(&slot->eval_state,
								 pgb_pack_eval_state(next_gen, false, 0u));
	return next_gen;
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

/*
 * Read a consistent telemetry triple from the three mutually exclusive
 * decision counters (allows_total, rejects_total, shadows_total).
 * Always satisfies *hits == allows + *rejects + *shadows >= *rejects + *shadows,
 * even concurrently with pgb_slot_reset_stats().
 */
static inline void
pgb_slot_read_stats(PgbRuleSlot *slot,
					uint64_t *hits,
					uint64_t *rejects,
					uint64_t *shadows)
{
	uint64_t a;
	uint64_t r;
	uint64_t s;

	a = pgb_atomic_load_relaxed_u64(&slot->allows_total);
	r = pgb_atomic_load_relaxed_u64(&slot->rejects_total);
	s = pgb_atomic_load_relaxed_u64(&slot->shadows_total);
	if (hits != NULL)
		*hits = a + r + s;
	if (rejects != NULL)
		*rejects = r;
	if (shadows != NULL)
		*shadows = s;
}

static inline uint64_t
pgb_slot_allows(PgbRuleSlot *slot)
{
	return pgb_atomic_load_relaxed_u64(&slot->allows_total);
}

static inline uint64_t
pgb_slot_hits(PgbRuleSlot *slot)
{
	uint64_t hits;

	pgb_slot_read_stats(slot, &hits, NULL, NULL);
	return hits;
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
 * Backend-Local Read-Only Snapshot & Deterministic Expected O(1) Matcher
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

/* Compute hash bucket capacity (power of 2 >= 2 * max_rules), or 0 on bad arg. */
uint32_t pgb_snapshot_bucket_cap(uint32_t max_rules);

/* Compute exact caller-buffer size (bytes) needed by pgb_snapshot_init(). */
size_t pgb_snapshot_required_bytes(uint32_t max_rules);

/*
 * Bind caller-owned zero-malloc storage to `snap`.
 *
 * Effective-type contract (ISO C99 6.5p6): `buf` MUST point to dynamically
 * allocated storage with no declared type (e.g., malloc() or PostgreSQL
 * MemoryContextAlloc()), NOT a declared byte array such as `uint8_t buf[]`.
 * For stack or static typed arrays, use pgb_snapshot_init_typed() instead.
 * Returns false on invalid arguments or insufficient buffer size.
 */
bool pgb_snapshot_init(PgbLocalSnapshot *snap,
					   void *buf,
					   size_t buf_size,
					   uint32_t max_rules);

/*
 * Bind caller-owned typed arrays (`entries[max_rules]` and `buckets[bucket_cap]`)
 * to `snap` (safe for stack or static storage without effective-type aliasing).
 * `bucket_cap` must be a power of 2 >= pgb_snapshot_bucket_cap(max_rules).
 */
bool pgb_snapshot_init_typed(PgbLocalSnapshot *snap,
							 PgbRuleSpec *entries,
							 uint32_t max_rules,
							 int32_t *buckets,
							 uint32_t bucket_cap);

/*
 * Rebuild backend-local snapshot from shared `slots[0..slot_count-1]`.
 * Skips unused slots and any slot whose eval_state has PGB_EVAL_RETIRED_BIT set.
 * Zero malloc, zero string ops. Caller should hold shared read lock during
 * rebuild (only triggered on rare rule_epoch changes).
 *
 * Returns true if all active rules fit into `snap->max_rules` (setting
 * `snap->cached_epoch = epoch`), or false if active rules exceeded capacity
 * (resetting `snap->cached_epoch = 0ULL` so the truncated snapshot is not
 * marked current).
 */
bool pgb_snapshot_rebuild(PgbLocalSnapshot *snap,
						  PgbRuleSlot *slots,
						  uint32_t slot_count,
						  uint64_t epoch);

/*
 * Deterministic expected O(1) lookup across the 8 precedence patterns,
 * skipping any absent pattern via `present_mask`. Returns pointer into
 * `snap->entries` (valid until next rebuild) or NULL if no rule matches.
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
 * Lock-free acquire for a matched rule slot (pinned via eval_state across
 * concurrency, GCRA, and telemetry counter updates).
 *
 * - `clock_ok` / `now_ns` are ONLY inspected when `spec->max_qps > 0`;
 *   callers may pass (false, 0) for pure concurrency/trip rules without
 *   issuing any clock syscall. When `spec->max_qps > 0 && !clock_ok`, GCRA
 *   fails open without modifying `gcra_tat_ns`.
 * - When `ledger_full` is true:
 *     * Enforce mode with `max_concurrency > 0` rejects with
 *       PGB_REASON_CONCURRENCY without acquiring a slot.
 *     * Shadow mode skips slot acquisition (slot_acquired = false) while
 *       still counting shadow violations when active_count >= limit.
 */
PgbAcquireResult pgb_try_acquire(PgbRuleSlot *slot,
								 const PgbRuleSpec *spec,
								 bool global_shadow,
								 bool clock_ok,
								 uint64_t now_ns,
								 bool ledger_full);

/*
 * Lock-free saturating release validated against `expected_gen`.
 * Returns true if active_count was decremented, false if generation mismatched
 * or active_count was already 0 (never underflows uint32).
 */
bool pgb_release(PgbRuleSlot *slot, uint64_t expected_gen);

/*
 * Lock-free monotonic 1-second log rate limiter using a single-word 64-bit
 * atomic CAS update on `*window_state` packing `(sec48 << 16) | count16`.
 *
 * Bounds:
 *   - `max_per_sec` saturates at 65535 (16-bit per-second counter; 0 always
 *     returns false).
 *   - `now_sec` saturates at 2^48 - 1 (0x0000FFFFFFFFFFFFULL).
 *
 * Never moves the window backward; returns true iff this event is within
 * `max_per_sec` for `now_sec`.
 */
bool pgb_log_rate_allow(pgb_atomic_u64 *window_state,
						uint64_t now_sec,
						uint32_t max_per_sec);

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
