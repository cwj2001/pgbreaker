/*-------------------------------------------------------------------------
 *
 * test_pgb_core.c
 *    Exhaustive standalone unit and 64-thread concurrency stress test suite
 *    for pgbreaker's zero-postgres.h core engine (src/core/).
 *
 * Designed to compile and pass cleanly under:
 *   - Clang AddressSanitizer + UndefinedBehaviorSanitizer
 *   - Clang ThreadSanitizer
 *   - GCC / Clang -O2 Release (-std=c99 -Wall -Wextra -Werror)
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_core.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------
 * Minimal Test Harness
 * -------------------------------------------------------------------------
 */
static int            g_tests_run = 0;
static pgb_atomic_u64 g_assertions;

#define PGB_CHECK(cond)                                                     \
	do                                                                      \
	{                                                                       \
		(void) pgb_atomic_fetch_add_u64(&g_assertions, 1ULL);               \
		if (!(cond))                                                        \
		{                                                                   \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			exit(1);                                                        \
		}                                                                   \
	} while (0)

#define RUN_TEST(fn)                        \
	do                                      \
	{                                       \
		g_tests_run++;                      \
		fn();                               \
		printf("  [PASS] %s\n", #fn);       \
	} while (0)

static uint64_t
test_now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0ULL;
	return (uint64_t) ts.tv_sec * PGB_NS_PER_SEC + (uint64_t) ts.tv_nsec;
}

static void
setup_slot(PgbRuleSlot *slot,
		   uint32_t rule_id,
		   PgbRuleKey key,
		   int32_t max_concurrency,
		   int32_t max_qps,
		   int32_t burst,
		   bool shadow)
{
	pgb_slot_init(slot);
	slot->rule_id = rule_id;
	slot->key = key;
	slot->max_concurrency = max_concurrency;
	slot->max_qps = max_qps;
	slot->burst = burst;
	slot->shadow = shadow;
	slot->in_use = true;
	(void) pgb_slot_bump_gen(slot);
}

static PgbRuleSpec
spec_from_slot(PgbRuleSlot *slot, uint32_t slot_idx)
{
	PgbRuleSpec s;

	s.key = slot->key;
	s.rule_gen = pgb_slot_rule_gen(slot);
	s.slot_idx = slot_idx;
	s.rule_id = slot->rule_id;
	s.max_concurrency = slot->max_concurrency;
	s.max_qps = slot->max_qps;
	s.burst = slot->burst;
	s.shadow = slot->shadow;
	return s;
}

/* -------------------------------------------------------------------------
 * 1. Layout, Cacheline Separation, and Helper Tests
 * -------------------------------------------------------------------------
 */
static void
test_layout_and_helpers(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         gen;

	PGB_CHECK(sizeof(PgbRuleKey) == 16u);
	PGB_CHECK(sizeof(PgbRuleSlot) == 128u);
	PGB_CHECK(offsetof(PgbRuleSlot, active_state) == 64u);
	PGB_CHECK((offsetof(PgbRuleSlot, active_state) % PGB_CACHELINE_SIZE) == 0u);

	PGB_CHECK(pgb_effective_burst(10, 0) == 1);
	PGB_CHECK(pgb_effective_burst(5, 0) == 1);
	PGB_CHECK(pgb_effective_burst(1, -1) == 1);
	PGB_CHECK(pgb_effective_burst(50, 0) == 5);
	PGB_CHECK(pgb_effective_burst(500, -1) == 50);
	PGB_CHECK(pgb_effective_burst(500, 7) == 7);
	PGB_CHECK(pgb_effective_burst(-1, 0) == 1);

	PGB_CHECK(strcmp(pgb_reason_str(PGB_REASON_NONE), "none") == 0);
	PGB_CHECK(strcmp(pgb_reason_str(PGB_REASON_CONCURRENCY), "concurrency_limit") == 0);
	PGB_CHECK(strcmp(pgb_reason_str(PGB_REASON_QPS), "qps_limit") == 0);

	/* Verify pgb_slot_reset_stats preserves active_count, rule_gen, gcra_tat_ns. */
	setup_slot(&slot, 1u, (PgbRuleKey){ 42, 0u, 0u }, 1, 10, 1, false);
	gen = pgb_slot_rule_gen(&slot);
	spec = spec_from_slot(&slot, 0u);
	PGB_CHECK(pgb_spec_needs_clock(&spec));

	ar = pgb_try_acquire(&slot, &spec, false, 1000000000ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	/* Second request rejects to increment rejects_total. */
	ar = pgb_try_acquire(&slot, &spec, false, 1000000000ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	/* Shadow hit to increment shadows_total. */
	ar = pgb_try_acquire(&slot, &spec, true, 1000000000ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	PGB_CHECK(pgb_slot_hits(&slot) == 3ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);

	pgb_slot_reset_stats(&slot);
	PGB_CHECK(pgb_slot_hits(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_shadows(&slot) == 0ULL);
	/* Critical invariant: active_count and rule_gen MUST remain intact! */
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	PGB_CHECK(pgb_slot_rule_gen(&slot) == gen);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) != 0ULL);

	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
}

/* -------------------------------------------------------------------------
 * 2. Matcher Precedence, present_mask, Collisions, and Updates
 * -------------------------------------------------------------------------
 */
static void
test_matcher_precedence_all_8_levels(void)
{
	PgbRuleSlot        slots[8];
	PgbLocalSnapshot   snap;
	size_t             need;
	void              *buf;
	const PgbRuleSpec *hit;
	const int64_t      q = -4829103847129384LL;
	const uint32_t     d = 16384u;
	const uint32_t     r = 24576u;
	PgbRuleKey         keys[8];
	PgbRuleKey         lookup;
	uint32_t           i;

	keys[0] = (PgbRuleKey){ q, d, r };
	keys[1] = (PgbRuleKey){ q, d, 0u };
	keys[2] = (PgbRuleKey){ q, 0u, r };
	keys[3] = (PgbRuleKey){ q, 0u, 0u };
	keys[4] = (PgbRuleKey){ 0, d, r };
	keys[5] = (PgbRuleKey){ 0, d, 0u };
	keys[6] = (PgbRuleKey){ 0, 0u, r };
	keys[7] = (PgbRuleKey){ 0, 0u, 0u };

	for (i = 0u; i < 8u; i++)
	{
		PGB_CHECK(pgb_key_pattern(keys[i]) == (uint8_t) i);
		setup_slot(&slots[i], 100u + i, keys[i], 10, -1, 0, false);
	}

	need = pgb_snapshot_required_bytes(16u);
	buf = malloc(need);
	PGB_CHECK(buf != NULL);
	PGB_CHECK(pgb_snapshot_init(&snap, buf, need, 16u));

	lookup = (PgbRuleKey){ q, d, r };

	/* Remove highest-precedence rule one by one and assert exact fallback. */
	for (i = 0u; i < 8u; i++)
	{
		pgb_snapshot_rebuild(&snap, slots, 8u, (uint64_t) (i + 1u));
		PGB_CHECK(snap.cached_epoch == (uint64_t) (i + 1u));
		PGB_CHECK(snap.rule_count == 8u - i);

		hit = pgb_match(&snap, lookup);
		PGB_CHECK(hit != NULL);
		PGB_CHECK(hit->rule_id == 100u + i);
		PGB_CHECK(hit->slot_idx == i);

		/* Disable this slot and advance generation. */
		slots[i].in_use = false;
		(void) pgb_slot_bump_gen(&slots[i]);
	}

	/* All 8 removed => empty snapshot => NULL. */
	pgb_snapshot_rebuild(&snap, slots, 8u, 9ULL);
	PGB_CHECK(snap.rule_count == 0u);
	PGB_CHECK(snap.present_mask == 0u);
	PGB_CHECK(pgb_match(&snap, lookup) == NULL);

	free(buf);
}

static void
test_matcher_present_mask_and_wildcards(void)
{
	PgbRuleSlot        slots[16];
	PgbLocalSnapshot   snap;
	uint8_t            raw_buf[8192]; /* test deliberately unaligned +1 offset */
	const PgbRuleSpec *hit;
	uint32_t           i;

	for (i = 0u; i < 16u; i++)
		pgb_slot_init(&slots[i]);

	PGB_CHECK(sizeof(raw_buf) > pgb_snapshot_required_bytes(16u) + 1u);
	PGB_CHECK(pgb_snapshot_init(&snap, raw_buf + 1, sizeof(raw_buf) - 1u, 16u));

	/* Only (q, 0, 0) configured => present_mask == (1 << 3). */
	setup_slot(&slots[0], 1u, (PgbRuleKey){ INT64_MIN, 0u, 0u }, 0, -1, 0, false);
	setup_slot(&slots[1], 2u, (PgbRuleKey){ INT64_MAX, 0u, 0u }, 5, -1, 0, false);
	pgb_snapshot_rebuild(&snap, slots, 16u, 1ULL);
	PGB_CHECK(snap.present_mask == (uint8_t) (1u << 3));

	/* Incoming query_id == 0 must NOT match (q, 0, 0) rules. */
	PGB_CHECK(pgb_match(&snap, (PgbRuleKey){ 0, 100u, 200u }) == NULL);

	/* Signed extreme query_id values must match cleanly. */
	hit = pgb_match(&snap, (PgbRuleKey){ INT64_MIN, 100u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 1u);
	hit = pgb_match(&snap, (PgbRuleKey){ INT64_MAX, 0u, 0u });
	PGB_CHECK(hit != NULL && hit->rule_id == 2u);

	/* Add (0, d, 0) and (0, 0, r) and (0, 0, 0). */
	setup_slot(&slots[2], 3u, (PgbRuleKey){ 0, 100u, 0u }, 10, -1, 0, false);
	setup_slot(&slots[3], 4u, (PgbRuleKey){ 0, 0u, 200u }, 20, -1, 0, false);
	setup_slot(&slots[4], 5u, (PgbRuleKey){ 0, 0u, 0u }, 30, -1, 0, false);
	pgb_snapshot_rebuild(&snap, slots, 16u, 2ULL);
	PGB_CHECK(snap.present_mask == (uint8_t) ((1u << 3) | (1u << 5) | (1u << 6) | (1u << 7)));

	/* query_id == 0 with (d=100, r=200) must pick (0, d, 0) over (0, 0, r). */
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 100u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 3u);

	/* query_id == 0 with (d=999, r=200) must pick (0, 0, r). */
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 999u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 4u);

	/* query_id == 0 with (d=999, r=999) must pick (0, 0, 0). */
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 999u, 999u });
	PGB_CHECK(hit != NULL && hit->rule_id == 5u);

	/* query_id != 0 unmatched with (d=0, r=200) skips d-patterns and matches (0, 0, r). */
	hit = pgb_match(&snap, (PgbRuleKey){ 777, 0u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 4u);

	/* (0, 0, 0) incoming key matches (0, 0, 0). */
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 0u, 0u });
	PGB_CHECK(hit != NULL && hit->rule_id == 5u);

	/* Defensive duplicate key test: newer rule_gen wins. */
	setup_slot(&slots[5], 99u, (PgbRuleKey){ 0, 100u, 0u }, 42, -1, 0, true);
	(void) pgb_slot_bump_gen(&slots[5]);
	pgb_snapshot_rebuild(&snap, slots, 16u, 3ULL);
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 100u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 99u && hit->max_concurrency == 42 && hit->shadow);
}

static void
test_matcher_collisions_and_init_edges(void)
{
	PgbRuleSlot       *slots;
	PgbLocalSnapshot   snap;
	size_t             need;
	void              *buf;
	const PgbRuleSpec *hit;
	uint32_t           i;
	const uint32_t     n = PGB_DEFAULT_MAX_RULES;

	/* Init edge cases */
	PGB_CHECK(pgb_snapshot_required_bytes(0u) == 0u);
	PGB_CHECK(pgb_snapshot_required_bytes(PGB_MAX_RULES_LIMIT + 1u) == 0u);
	PGB_CHECK(!pgb_snapshot_init(NULL, (void *) 1, 1024u, 16u));
	PGB_CHECK(!pgb_snapshot_init(&snap, NULL, 1024u, 16u));
	PGB_CHECK(!pgb_snapshot_init(&snap, &slots, 4u, 16u)); /* too small */
	PGB_CHECK(pgb_match(NULL, (PgbRuleKey){ 1, 1u, 1u }) == NULL);

	/* Fill all 1024 rule slots to exercise open-addressing collisions at 50% load. */
	slots = (PgbRuleSlot *) calloc(n, sizeof(PgbRuleSlot));
	PGB_CHECK(slots != NULL);

	for (i = 0u; i < n; i++)
	{
		PgbRuleKey k;

		k.query_id = (int64_t) ((i + 1u) * 2654435761ULL);
		k.db_oid = (i % 7u == 0u) ? 0u : (1000u + (i % 13u));
		k.role_oid = (i % 5u == 0u) ? 0u : (2000u + (i % 11u));
		setup_slot(&slots[i], i + 1u, k, (int32_t) (i % 32u), -1, 0, false);
	}

	need = pgb_snapshot_required_bytes(n);
	buf = malloc(need);
	PGB_CHECK(buf != NULL);
	PGB_CHECK(pgb_snapshot_init(&snap, buf, need, n));
	PGB_CHECK(snap.bucket_cap == n * 2u);

	pgb_snapshot_rebuild(&snap, slots, n, 42ULL);
	PGB_CHECK(snap.rule_count == n);

	for (i = 0u; i < n; i++)
	{
		hit = pgb_match(&snap, slots[i].key);
		PGB_CHECK(hit != NULL);
		PGB_CHECK(hit->rule_id == i + 1u);
		PGB_CHECK(hit->slot_idx == i);
	}

	/* Missing keys return NULL. */
	for (i = 0u; i < 64u; i++)
	{
		PgbRuleKey miss;

		miss.query_id = -9999999LL - (int64_t) i;
		miss.db_oid = 77777u;
		miss.role_oid = 88888u;
		PGB_CHECK(pgb_match(&snap, miss) == NULL);
	}

	/* Remove even-numbered rules, update odd-numbered rules, rebuild & re-verify. */
	for (i = 0u; i < n; i++)
	{
		if ((i & 1u) == 0u)
		{
			slots[i].in_use = false;
			(void) pgb_slot_bump_gen(&slots[i]);
		}
		else
		{
			slots[i].max_concurrency = 999;
		}
	}

	pgb_snapshot_rebuild(&snap, slots, n, 43ULL);
	PGB_CHECK(snap.rule_count == n / 2u);

	for (i = 0u; i < n; i++)
	{
		hit = pgb_match(&snap, slots[i].key);
		if ((i & 1u) == 0u)
		{
			PGB_CHECK(hit == NULL);
		}
		else
		{
			PGB_CHECK(hit != NULL && hit->rule_id == i + 1u &&
					  hit->max_concurrency == 999);
		}
	}

	free(buf);
	free(slots);
}

/* -------------------------------------------------------------------------
 * 3. Concurrency Limiter, Shadow Mode, Stale Generation, No Underflow
 * -------------------------------------------------------------------------
 */
static void
test_concurrency_trip_limit_and_shadow(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         gen;

	/* 3a: Trip rule (max_concurrency == 0) in enforce vs shadow mode. */
	setup_slot(&slot, 10u, (PgbRuleKey){ 123, 0u, 0u }, 0, -1, 0, false);
	spec = spec_from_slot(&slot, 0u);
	PGB_CHECK(!pgb_spec_needs_clock(&spec));

	/* Enforce trip: immediate reject, zero clock, zero slot acquired. */
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	PGB_CHECK(ar.reason == PGB_REASON_CONCURRENCY);
	PGB_CHECK(!ar.slot_acquired && !ar.stale_gen);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 1ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);

	/* Global shadow overrides enforce trip and tracks live active_count. */
	ar = pgb_try_acquire(&slot, &spec, true, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW);
	PGB_CHECK(ar.reason == PGB_REASON_CONCURRENCY);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* 3b: Concurrency limit N = 3 (enforce). */
	setup_slot(&slot, 11u, (PgbRuleKey){ 124, 0u, 0u }, 3, -1, 0, false);
	spec = spec_from_slot(&slot, 0u);
	gen = spec.rule_gen;

	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 3u);

	/* 4th & 5th reject immediately. */
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && !ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 3u);
	PGB_CHECK(pgb_slot_hits(&slot) == 5ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 2ULL);

	/* Release 1 -> next acquire succeeds. */
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 3u);

	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* 3c: Per-rule shadow mode with max_concurrency = 2. */
	setup_slot(&slot, 12u, (PgbRuleKey){ 125, 0u, 0u }, 2, -1, 0, true);
	spec = spec_from_slot(&slot, 0u);

	/* First 2 are within limit -> ALLOW (not counted in shadows_total). */
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_shadows(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* 3rd & 4th exceed limit -> SHADOW, still track active_count accurately! */
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW &&
			  ar.reason == PGB_REASON_CONCURRENCY && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 4u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 2ULL);

	/* Release 1 -> active_count=3 (still >= 2), so next acquire is STILL SHADOW. */
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 4u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 3ULL);

	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* 3d: Unlimited rule (max_concurrency = -1, max_qps = -1). */
	setup_slot(&slot, 13u, (PgbRuleKey){ 126, 0u, 0u }, -1, -1, 0, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
}

static void
test_concurrency_stale_gen_and_no_underflow(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      old_spec;
	PgbRuleSpec      new_spec;
	PgbAcquireResult ar;
	uint64_t         old_gen;
	uint64_t         new_gen;

	setup_slot(&slot, 20u, (PgbRuleKey){ 500, 0u, 0u }, 2, -1, 0, false);
	old_spec = spec_from_slot(&slot, 0u);
	old_gen = old_spec.rule_gen;

	/* Acquire under old_gen. */
	ar = pgb_try_acquire(&slot, &old_spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Control plane removes and reuses slot -> bumps rule_gen. */
	new_gen = pgb_slot_bump_gen(&slot);
	PGB_CHECK(new_gen != old_gen);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	new_spec = spec_from_slot(&slot, 0u);
	PGB_CHECK(new_spec.rule_gen == new_gen);

	/* New worker acquires under new_gen. */
	ar = pgb_try_acquire(&slot, &new_spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Stale worker tries to release old_gen: MUST fail and leave active_count == 1! */
	PGB_CHECK(!pgb_release(&slot, old_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Stale worker tries to acquire with old_spec: fail-open, stale_gen=true, no pollution. */
	ar = pgb_try_acquire(&slot, &old_spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.stale_gen && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* New worker releases new_gen -> active_count == 0. */
	PGB_CHECK(pgb_release(&slot, new_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* Double release / extra releases MUST NOT underflow uint32! */
	PGB_CHECK(!pgb_release(&slot, new_gen));
	PGB_CHECK(!pgb_release(&slot, new_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* NULL / zero-gen defensive guards. */
	PGB_CHECK(!pgb_release(NULL, new_gen));
	PGB_CHECK(!pgb_release(&slot, 0ULL));
	ar = pgb_try_acquire(NULL, &new_spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	ar = pgb_try_acquire(&slot, NULL, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
}

/* -------------------------------------------------------------------------
 * 4. GCRA Smooth QPS, Burst, Combined Mode, Clock Jumps & Overflow Safety
 * -------------------------------------------------------------------------
 */
static void
test_gcra_burst_and_rate_accuracy(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         t;
	uint64_t         allowed;
	uint32_t         i;
	const uint64_t   ms = 1000000ULL;

	/* 4a: 10 QPS (T = 100ms), burst = 5. */
	setup_slot(&slot, 30u, (PgbRuleKey){ 300, 0u, 0u }, -1, 10, 5, false);
	spec = spec_from_slot(&slot, 0u);
	t = 1000ULL * ms;

	/* Exact burst of 5 allowed at t = 1000ms. */
	for (i = 0u; i < 5u; i++)
	{
		ar = pgb_try_acquire(&slot, &spec, false, t);
		PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	}
	/* 6th at same instant rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, t);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);

	/* 1ms before emission interval: still rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, t + 99ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);

	/* Exactly at t + 100ms: 1 allowed, next rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, t + 100ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, t + 100ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 4b: Sustained steady rate over 10 seconds at 50 QPS, default burst (= 5). */
	setup_slot(&slot, 31u, (PgbRuleKey){ 301, 0u, 0u }, -1, 50, 0, false);
	spec = spec_from_slot(&slot, 0u);
	allowed = 0ULL;
	/* Hammer every 1ms for 10,000ms (10,000 attempts). */
	for (i = 0u; i < 10000u; i++)
	{
		ar = pgb_try_acquire(&slot, &spec, false, 5000ULL * ms + (uint64_t) i * ms);
		if (ar.decision == PGB_DECISION_ALLOW)
			allowed++;
	}
	/* Expected: initial burst 5 + (10000ms / 20ms - 1) = 504 (strictly within 500..505). */
	PGB_CHECK(allowed >= 500ULL && allowed <= 505ULL);

	/* 4c: Strict pacing (burst = 1) at 10 QPS. */
	setup_slot(&slot, 32u, (PgbRuleKey){ 302, 0u, 0u }, -1, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	ar = pgb_try_acquire(&slot, &spec, false, 1099ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	ar = pgb_try_acquire(&slot, &spec, false, 1100ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* 4d: GCRA shadow mode counts only excess queries in shadows_total. */
	setup_slot(&slot, 33u, (PgbRuleKey){ 303, 0u, 0u }, -1, 10, 2, true);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);
}

static void
test_gcra_combined_with_concurrency(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	const uint64_t   ms = 1000000ULL;

	/* max_concurrency = 2, max_qps = 10 (T = 100ms), burst = 1. */
	setup_slot(&slot, 40u, (PgbRuleKey){ 400, 0u, 0u }, 2, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);

	/* Req 1 at t=1000ms: passes both concurrency (0->1) and GCRA. */
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Req 2 at t=1000ms: fails GCRA -> MUST roll back concurrency slot cleanly! */
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_QPS && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Req 3 at t=1100ms: passes both concurrency (1->2) and GCRA. */
	ar = pgb_try_acquire(&slot, &spec, false, 1100ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Req 4 at t=1200ms: fails concurrency BEFORE GCRA -> GCRA token NOT burned! */
	ar = pgb_try_acquire(&slot, &spec, false, 1200ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_CONCURRENCY && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Release 1 slot; Req 5 at SAME t=1200ms succeeds both concurrency & GCRA! */
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	ar = pgb_try_acquire(&slot, &spec, false, 1200ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
}

static void
test_gcra_clock_jumps_and_overflow(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	const uint64_t   ms = 1000000ULL;
	const uint64_t   sec = PGB_NS_PER_SEC;

	setup_slot(&slot, 45u, (PgbRuleKey){ 450, 0u, 0u }, -1, 10, 2, false);
	spec = spec_from_slot(&slot, 0u);

	/* 1. Start at t = 0: works cleanly. */
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 0ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 2. Huge forward jump (+10 years): immediate allow + full burst of 2. */
	ar = pgb_try_acquire(&slot, &spec, false, 315360000ULL * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 315360000ULL * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, 315360000ULL * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 3. Small backward jitter (-5ms, e.g. thread preemption): MUST still reject! */
	ar = pgb_try_acquire(&slot, &spec, false, 315360000ULL * sec - 5ULL * ms);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 4. Catastrophic backward jump (-120s > 60s heal threshold): heals cleanly! */
	ar = pgb_try_acquire(&slot, &spec, false, (315360000ULL - 120ULL) * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	/* Burst of 2 respected at new clock epoch. */
	ar = pgb_try_acquire(&slot, &spec, false, (315360000ULL - 120ULL) * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, (315360000ULL - 120ULL) * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 5. Near-UINT64_MAX clock value: zero uint64 wraparound / UBSan clean. */
	setup_slot(&slot, 46u, (PgbRuleKey){ 451, 0u, 0u }, -1, 10, 2, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, UINT64_MAX - 50ULL);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == UINT64_MAX);
	ar = pgb_try_acquire(&slot, &spec, false, UINT64_MAX);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* 6. Extreme max_qps = INT32_MAX & burst = INT32_MAX: zero overflow! */
	setup_slot(&slot, 47u, (PgbRuleKey){ 452, 0u, 0u }, -1, INT32_MAX, INT32_MAX, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* Extreme max_qps = 1 & burst = INT32_MAX: burst_window multiplication safe! */
	setup_slot(&slot, 48u, (PgbRuleKey){ 453, 0u, 0u }, -1, 1, INT32_MAX, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, 1000ULL * sec);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
}

/* -------------------------------------------------------------------------
 * 5. Slot Ledger Tests (LIFO, Cookie, Subxact Drain, Reparent, Overflow)
 * -------------------------------------------------------------------------
 */
typedef struct DrainLog
{
	PgbRuleSlot *slots;
	uint32_t     count;
	uint32_t     released_slots[PGB_LEDGER_MAX_DEPTH];
	uint64_t     released_gens[PGB_LEDGER_MAX_DEPTH];
} DrainLog;

static void
drain_log_cb(uint32_t slot_idx, uint64_t rule_gen, void *ctx)
{
	DrainLog *log = (DrainLog *) ctx;

	PGB_CHECK(log->count < PGB_LEDGER_MAX_DEPTH);
	log->released_slots[log->count] = slot_idx;
	log->released_gens[log->count] = rule_gen;
	log->count++;
	if (log->slots != NULL)
		(void) pgb_release(&log->slots[slot_idx], rule_gen);
}

static void
test_ledger_lifo_cookie_and_overflow(void)
{
	PgbSlotLedger  ledger;
	PgbLedgerEntry out;
	uint32_t       i;

	pgb_ledger_init(&ledger);
	PGB_CHECK(pgb_ledger_is_empty(&ledger));
	PGB_CHECK(!pgb_ledger_is_full(&ledger));
	PGB_CHECK(pgb_ledger_depth(&ledger) == 0u);
	PGB_CHECK(!pgb_ledger_pop(&ledger, &out));
	PGB_CHECK(!pgb_ledger_pop_by_cookie(&ledger, 123ULL, &out));

	/* Fill all 32 slots. */
	for (i = 0u; i < PGB_LEDGER_MAX_DEPTH; i++)
	{
		PGB_CHECK(pgb_ledger_push_tagged(&ledger, i, 100ULL + i, 1u, 1000ULL + i));
	}
	PGB_CHECK(pgb_ledger_is_full(&ledger));
	PGB_CHECK(pgb_ledger_depth(&ledger) == PGB_LEDGER_MAX_DEPTH);

	/* Overflow attempts fail-open cleanly without corrupting stack. */
	PGB_CHECK(!pgb_ledger_push(&ledger, 99u, 999ULL, 1u));
	PGB_CHECK(!pgb_ledger_push_tagged(&ledger, 99u, 999ULL, 1u, 9999ULL));
	PGB_CHECK(ledger.overflow_count == 2u);
	PGB_CHECK(pgb_ledger_depth(&ledger) == PGB_LEDGER_MAX_DEPTH);

	/* Pop all 32 in strict LIFO order. */
	for (i = PGB_LEDGER_MAX_DEPTH; i > 0u; i--)
	{
		PGB_CHECK(pgb_ledger_pop(&ledger, &out));
		PGB_CHECK(out.slot_idx == i - 1u);
		PGB_CHECK(out.rule_gen == 100ULL + (i - 1u));
		PGB_CHECK(out.cookie == 1000ULL + (i - 1u));
	}
	PGB_CHECK(pgb_ledger_is_empty(&ledger));

	/* Out-of-order cookie pop (simulating cursors + skipped nested queries). */
	PGB_CHECK(pgb_ledger_push_tagged(&ledger, 1u, 11ULL, 1u, 0xAAA1ULL));
	PGB_CHECK(pgb_ledger_push_tagged(&ledger, 2u, 22ULL, 1u, 0xBBB2ULL));
	PGB_CHECK(pgb_ledger_push_tagged(&ledger, 3u, 33ULL, 1u, 0xCCC3ULL));

	/* Unmatched inner query cookie does NOT disturb stack. */
	PGB_CHECK(!pgb_ledger_pop_by_cookie(&ledger, 0xDEADULL, &out));
	PGB_CHECK(pgb_ledger_depth(&ledger) == 3u);

	/* Close middle cursor 0xBBB2 out of order. */
	PGB_CHECK(pgb_ledger_pop_by_cookie(&ledger, 0xBBB2ULL, &out));
	PGB_CHECK(out.slot_idx == 2u && out.rule_gen == 22ULL);
	PGB_CHECK(pgb_ledger_depth(&ledger) == 2u);

	/* Remaining entries stay in order: 0xAAA1 then 0xCCC3. */
	PGB_CHECK(pgb_ledger_pop(&ledger, &out));
	PGB_CHECK(out.cookie == 0xCCC3ULL);
	PGB_CHECK(pgb_ledger_pop(&ledger, &out));
	PGB_CHECK(out.cookie == 0xAAA1ULL);
	PGB_CHECK(pgb_ledger_is_empty(&ledger));
}

static void
test_ledger_subxact_reparent_and_drain_all(void)
{
	PgbRuleSlot      slots[4];
	PgbRuleSpec      specs[4];
	PgbSlotLedger    ledger;
	PgbAcquireResult ar;
	DrainLog         log;
	uint32_t         drained;
	uint32_t         i;

	for (i = 0u; i < 4u; i++)
	{
		setup_slot(&slots[i], i + 1u, (PgbRuleKey){ (int64_t) (i + 1u), 0u, 0u },
				   10, -1, 0, false);
		specs[i] = spec_from_slot(&slots[i], i);
	}

	pgb_ledger_init(&ledger);

	/* Acquire across subxids: 1 (outer), 2 (sp1), 3 (sp2 inside sp1), 1 (interleaved). */
	ar = pgb_try_acquire(&slots[0], &specs[0], false, 0ULL);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 0u, specs[0].rule_gen, 1u));

	ar = pgb_try_acquire(&slots[1], &specs[1], false, 0ULL);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 1u, specs[1].rule_gen, 2u));

	ar = pgb_try_acquire(&slots[2], &specs[2], false, 0ULL);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 2u, specs[2].rule_gen, 3u));

	ar = pgb_try_acquire(&slots[3], &specs[3], false, 0ULL);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 3u, specs[3].rule_gen, 1u));

	/* RELEASE SAVEPOINT sp2 (subxid 3 -> parent subxid 2). */
	pgb_ledger_reparent_subxact(&ledger, 3u, 2u);

	/* ROLLBACK TO SAVEPOINT sp1 (abort subxid 2) must drain BOTH slot 2 and slot 1 in LIFO! */
	memset(&log, 0, sizeof(log));
	log.slots = slots;
	drained = pgb_ledger_drain_subxact(&ledger, 2u, drain_log_cb, &log);
	PGB_CHECK(drained == 2u);
	PGB_CHECK(log.count == 2u);
	PGB_CHECK(log.released_slots[0] == 2u); /* LIFO: slot 2 first */
	PGB_CHECK(log.released_slots[1] == 1u); /* then slot 1 */
	PGB_CHECK(pgb_ledger_depth(&ledger) == 2u);
	PGB_CHECK(pgb_slot_active_count(&slots[0]) == 1u);
	PGB_CHECK(pgb_slot_active_count(&slots[1]) == 0u);
	PGB_CHECK(pgb_slot_active_count(&slots[2]) == 0u);
	PGB_CHECK(pgb_slot_active_count(&slots[3]) == 1u);

	/* Xact abort / backend exit: drain_all releases remaining entries (slot 3, then slot 0). */
	memset(&log, 0, sizeof(log));
	log.slots = slots;
	drained = pgb_ledger_drain_all(&ledger, drain_log_cb, &log);
	PGB_CHECK(drained == 2u);
	PGB_CHECK(log.count == 2u);
	PGB_CHECK(log.released_slots[0] == 3u);
	PGB_CHECK(log.released_slots[1] == 0u);
	PGB_CHECK(pgb_ledger_is_empty(&ledger));

	/* Idempotent empty drain_all. */
	PGB_CHECK(pgb_ledger_drain_all(&ledger, drain_log_cb, &log) == 0u);

	for (i = 0u; i < 4u; i++)
		PGB_CHECK(pgb_slot_active_count(&slots[i]) == 0u);
}

/* -------------------------------------------------------------------------
 * 6. 64-Thread Concurrency Stress Test (Acquire/Release + GCRA + rule_gen)
 * -------------------------------------------------------------------------
 */
#define STRESS_WORKERS     64u
#define STRESS_SLOTS       12u
#define STRESS_ITERS       2500u
#define STRESS_SLOT0_LIMIT 8u

typedef struct StressState
{
	PgbRuleSlot      slots[STRESS_SLOTS];
	pgb_atomic_u64   global_epoch;
	pgb_atomic_u32   stop_churner;
	pgb_atomic_u64   total_allows;
	pgb_atomic_u64   total_rejects;
	pgb_atomic_u64   total_shadows;
	pgb_atomic_u64   total_stales;
	pgb_atomic_u64   slot0_attempts;
	pgb_atomic_u64   slot2_attempts;
	pgb_atomic_u64   churn_bumps;
	pthread_rwlock_t meta_lock;
} StressState;

typedef struct WorkerArg
{
	StressState *st;
	uint32_t     tid;
} WorkerArg;

static uint32_t
xorshift32(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

static void
stress_release_cb(uint32_t slot_idx, uint64_t rule_gen, void *ctx)
{
	StressState *st = (StressState *) ctx;

	if (slot_idx < STRESS_SLOTS)
		(void) pgb_release(&st->slots[slot_idx], rule_gen);
}

static void *
stress_churner_fn(void *arg)
{
	StressState *st = (StressState *) arg;
	uint32_t     rng = 0xC0FFEE11u;
	uint32_t     idx;
	uint64_t     ep;
	struct timespec pause_ts;

	pause_ts.tv_sec = 0;
	pause_ts.tv_nsec = 200000L; /* 200us */

	while (pgb_atomic_load_acquire_u32(&st->stop_churner) == 0u)
	{
		/* Churn slots 6..11 (leave static invariant slots 0..5 untouched). */
		idx = 6u + (xorshift32(&rng) % 6u);

		pthread_rwlock_wrlock(&st->meta_lock);
		if ((xorshift32(&rng) & 3u) == 0u)
		{
			/* Toggle rule removal / reactivation with fresh rule_gen. */
			st->slots[idx].in_use = !st->slots[idx].in_use;
			(void) pgb_slot_bump_gen(&st->slots[idx]);
		}
		else
		{
			/* Bump generation and mutate limits & shadow flag. */
			st->slots[idx].in_use = true;
			st->slots[idx].max_concurrency = (int32_t) (xorshift32(&rng) % 10u);
			st->slots[idx].max_qps = ((xorshift32(&rng) & 1u) != 0u)
										 ? (int32_t) (20000u + (xorshift32(&rng) % 80000u))
										 : PGB_UNLIMITED;
			st->slots[idx].burst = 16;
			st->slots[idx].shadow = ((xorshift32(&rng) & 1u) != 0u);
			(void) pgb_slot_bump_gen(&st->slots[idx]);
		}
		if ((xorshift32(&rng) & 7u) == 0u)
			pgb_slot_reset_stats(&st->slots[idx]);

		ep = pgb_atomic_load_relaxed_u64(&st->global_epoch) + 1ULL;
		pgb_atomic_store_release_u64(&st->global_epoch, ep);
		pthread_rwlock_unlock(&st->meta_lock);

		pgb_atomic_fetch_add_u64(&st->churn_bumps, 1ULL);
		nanosleep(&pause_ts, NULL);
	}

	return NULL;
}

static void *
stress_worker_fn(void *arg)
{
	WorkerArg         *wa = (WorkerArg *) arg;
	StressState       *st = wa->st;
	PgbLocalSnapshot   snap;
	PgbSlotLedger      ledger;
	size_t             need;
	void              *buf;
	uint32_t           rng;
	uint32_t           iter;
	uint64_t           cur_epoch;
	uint32_t           target;
	PgbRuleKey         key;
	const PgbRuleSpec *spec;
	uint64_t           now_ns;
	PgbAcquireResult   ar;
	PgbLedgerEntry     ent;
	uint32_t           subxid;
	uint64_t           cookie;

	need = pgb_snapshot_required_bytes(PGB_MIN_RULES);
	buf = malloc(need);
	PGB_CHECK(buf != NULL);
	PGB_CHECK(pgb_snapshot_init(&snap, buf, need, PGB_MIN_RULES));
	pgb_ledger_init(&ledger);

	rng = 0x12345678u ^ (wa->tid * 2654435761u);

	for (iter = 0u; iter < STRESS_ITERS; iter++)
	{
		/* Refresh backend-local snapshot ONLY when epoch changed (zero lock normally!). */
		cur_epoch = pgb_atomic_load_acquire_u64(&st->global_epoch);
		if (snap.cached_epoch != cur_epoch)
		{
			pthread_rwlock_rdlock(&st->meta_lock);
			cur_epoch = pgb_atomic_load_acquire_u64(&st->global_epoch);
			pgb_snapshot_rebuild(&snap, st->slots, STRESS_SLOTS, cur_epoch);
			pthread_rwlock_unlock(&st->meta_lock);
		}

		target = xorshift32(&rng) % STRESS_SLOTS;
		key.query_id = (int64_t) (1000u + target);
		key.db_oid = 16384u;
		key.role_oid = 10u + (wa->tid % 4u);

		spec = pgb_match(&snap, key);
		if (spec == NULL)
			continue;

		now_ns = pgb_spec_needs_clock(spec) ? test_now_ns() : 0ULL;
		ar = pgb_try_acquire(&st->slots[spec->slot_idx], spec, false, now_ns);

		/* Verify static slot invariants under 64-thread contention. */
		if (spec->slot_idx == 0u)
		{
			pgb_atomic_fetch_add_u64(&st->slot0_attempts, 1ULL);
			PGB_CHECK(pgb_slot_active_count(&st->slots[0]) <= STRESS_SLOT0_LIMIT);
		}
		else if (spec->slot_idx == 2u)
		{
			pgb_atomic_fetch_add_u64(&st->slot2_attempts, 1ULL);
			PGB_CHECK(ar.decision == PGB_DECISION_REJECT && !ar.slot_acquired);
			PGB_CHECK(pgb_slot_active_count(&st->slots[2]) == 0u);
		}

		if (ar.stale_gen)
			pgb_atomic_fetch_add_u64(&st->total_stales, 1ULL);
		else if (ar.decision == PGB_DECISION_ALLOW)
			pgb_atomic_fetch_add_u64(&st->total_allows, 1ULL);
		else if (ar.decision == PGB_DECISION_REJECT)
			pgb_atomic_fetch_add_u64(&st->total_rejects, 1ULL);
		else if (ar.decision == PGB_DECISION_SHADOW)
			pgb_atomic_fetch_add_u64(&st->total_shadows, 1ULL);

		if (ar.slot_acquired)
		{
			subxid = 1u + (iter & 3u);
			cookie = ((uint64_t) wa->tid << 32) | (uint64_t) iter;

			if (!pgb_ledger_push_tagged(&ledger, spec->slot_idx,
										spec->rule_gen, subxid, cookie))
			{
				/* Ledger full fail-open: release immediately so nothing leaks. */
				(void) pgb_release(&st->slots[spec->slot_idx], spec->rule_gen);
			}
			else if ((iter & 7u) == 0u)
			{
				/* Simulate SAVEPOINT rollback partial drain. */
				(void) pgb_ledger_drain_subxact(&ledger, subxid,
												stress_release_cb, st);
			}
			else if ((iter & 31u) == 0u)
			{
				/* Simulate full transaction abort drain. */
				(void) pgb_ledger_drain_all(&ledger, stress_release_cb, st);
			}
			else if ((iter & 3u) != 0u)
			{
				/* Normal ExecutorEnd cookie-matched release. */
				if (pgb_ledger_pop_by_cookie(&ledger, cookie, &ent))
				{
					(void) pgb_release(&st->slots[ent.slot_idx], ent.rule_gen);
					/* Deliberate extra release to hammer saturating floor under contention. */
					if ((iter & 63u) == 1u)
						(void) pgb_release(&st->slots[ent.slot_idx], ent.rule_gen + 9999ULL);
				}
			}
			/* Otherwise keep on ledger briefly to simulate concurrent nested depth. */
		}
	}

	/* End-of-backend cleanup (mirrors before_shmem_exit). */
	(void) pgb_ledger_drain_all(&ledger, stress_release_cb, st);
	PGB_CHECK(pgb_ledger_is_empty(&ledger));

	free(buf);
	return NULL;
}

static void
test_stress_64_threads(void)
{
	StressState st;
	pthread_t   workers[STRESS_WORKERS];
	WorkerArg   args[STRESS_WORKERS];
	pthread_t   churner;
	uint32_t    i;

	memset(&st, 0, sizeof(st));
	PGB_CHECK(pthread_rwlock_init(&st.meta_lock, NULL) == 0);
	pgb_atomic_init_u64(&st.global_epoch, 1ULL);
	pgb_atomic_init_u32(&st.stop_churner, 0u);
	pgb_atomic_init_u64(&st.total_allows, 0ULL);
	pgb_atomic_init_u64(&st.total_rejects, 0ULL);
	pgb_atomic_init_u64(&st.total_shadows, 0ULL);
	pgb_atomic_init_u64(&st.total_stales, 0ULL);
	pgb_atomic_init_u64(&st.slot0_attempts, 0ULL);
	pgb_atomic_init_u64(&st.slot2_attempts, 0ULL);
	pgb_atomic_init_u64(&st.churn_bumps, 0ULL);

	/* Static invariant slots 0..5 */
	setup_slot(&st.slots[0], 1u, (PgbRuleKey){ 1000, 0u, 0u },
			   (int32_t) STRESS_SLOT0_LIMIT, -1, 0, false);
	setup_slot(&st.slots[1], 2u, (PgbRuleKey){ 1001, 0u, 0u },
			   4, -1, 0, true);
	setup_slot(&st.slots[2], 3u, (PgbRuleKey){ 1002, 0u, 0u },
			   0, -1, 0, false);
	setup_slot(&st.slots[3], 4u, (PgbRuleKey){ 1003, 0u, 0u },
			   -1, 50000, 64, false);
	setup_slot(&st.slots[4], 5u, (PgbRuleKey){ 1004, 0u, 0u },
			   12, 80000, 64, false);
	setup_slot(&st.slots[5], 6u, (PgbRuleKey){ 1005, 0u, 0u },
			   6, 40000, 32, true);

	/* Dynamic generation-churn slots 6..11 */
	for (i = 6u; i < STRESS_SLOTS; i++)
	{
		setup_slot(&st.slots[i], i + 1u, (PgbRuleKey){ (int64_t) (1000u + i), 0u, 0u },
				   5, 50000, 16, false);
	}

	PGB_CHECK(pthread_create(&churner, NULL, stress_churner_fn, &st) == 0);
	for (i = 0u; i < STRESS_WORKERS; i++)
	{
		args[i].st = &st;
		args[i].tid = i;
		PGB_CHECK(pthread_create(&workers[i], NULL, stress_worker_fn, &args[i]) == 0);
	}

	for (i = 0u; i < STRESS_WORKERS; i++)
		PGB_CHECK(pthread_join(workers[i], NULL) == 0);

	pgb_atomic_store_release_u32(&st.stop_churner, 1u);
	PGB_CHECK(pthread_join(churner, NULL) == 0);

	/* CRITICAL INVARIANT: active_count MUST be 0 on EVERY SINGLE SLOT! */
	for (i = 0u; i < STRESS_SLOTS; i++)
	{
		uint32_t active = pgb_slot_active_count(&st.slots[i]);

		if (active != 0u)
		{
			fprintf(stderr, "LEAK on slot %u: active_count=%u\n", i, active);
			PGB_CHECK(active == 0u);
		}
	}

	/* Verify exact accounting on static slots 0 and 2. */
	PGB_CHECK(pgb_slot_hits(&st.slots[0]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot0_attempts));
	PGB_CHECK(pgb_slot_hits(&st.slots[2]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot2_attempts));
	PGB_CHECK(pgb_slot_rejects(&st.slots[2]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot2_attempts));
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.total_allows) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.total_rejects) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.churn_bumps) > 0ULL);

	printf("    [64-thread stress] allows=%" PRIu64 " rejects=%" PRIu64
		   " shadows=%" PRIu64 " stale_gen=%" PRIu64 " gen_bumps=%" PRIu64 "\n",
		   pgb_atomic_load_relaxed_u64(&st.total_allows),
		   pgb_atomic_load_relaxed_u64(&st.total_rejects),
		   pgb_atomic_load_relaxed_u64(&st.total_shadows),
		   pgb_atomic_load_relaxed_u64(&st.total_stales),
		   pgb_atomic_load_relaxed_u64(&st.churn_bumps));

	pthread_rwlock_destroy(&st.meta_lock);
}

int
main(void)
{
	pgb_atomic_init_u64(&g_assertions, 0ULL);
	printf("Running pgbreaker core test suite...\n");

	RUN_TEST(test_layout_and_helpers);
	RUN_TEST(test_matcher_precedence_all_8_levels);
	RUN_TEST(test_matcher_present_mask_and_wildcards);
	RUN_TEST(test_matcher_collisions_and_init_edges);
	RUN_TEST(test_concurrency_trip_limit_and_shadow);
	RUN_TEST(test_concurrency_stale_gen_and_no_underflow);
	RUN_TEST(test_gcra_burst_and_rate_accuracy);
	RUN_TEST(test_gcra_combined_with_concurrency);
	RUN_TEST(test_gcra_clock_jumps_and_overflow);
	RUN_TEST(test_ledger_lifo_cookie_and_overflow);
	RUN_TEST(test_ledger_subxact_reparent_and_drain_all);
	RUN_TEST(test_stress_64_threads);

	printf("ALL %d CORE TESTS PASSED (%" PRIu64 " assertions, 0 leaks).\n",
		   g_tests_run, pgb_atomic_load_relaxed_u64(&g_assertions));
	return 0;
}
