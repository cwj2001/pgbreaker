/*-------------------------------------------------------------------------
 *
 * test_pgb_core.c
 *    Exhaustive standalone unit and 64-thread concurrency stress test suite
 *    for pgbreaker's zero-postgres.h core engine (src/core/).
 *
 * Designed to compile and pass cleanly under:
 *   - Clang AddressSanitizer + UndefinedBehaviorSanitizer (C99 & C11)
 *   - Clang ThreadSanitizer (C99 & C11)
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
 * Minimal Test Harness & Portable Thread Barrier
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

typedef struct PgbBarrier
{
	pthread_mutex_t mu;
	pthread_cond_t  cv;
	uint32_t        target;
	uint32_t        arrived;
	uint32_t        phase;
} PgbBarrier;

static void
pgb_barrier_init(PgbBarrier *b, uint32_t count)
{
	PGB_CHECK(pthread_mutex_init(&b->mu, NULL) == 0);
	PGB_CHECK(pthread_cond_init(&b->cv, NULL) == 0);
	b->target = count;
	b->arrived = 0u;
	b->phase = 0u;
}

static void
pgb_barrier_destroy(PgbBarrier *b)
{
	pthread_cond_destroy(&b->cv);
	pthread_mutex_destroy(&b->mu);
}

static void
pgb_barrier_wait(PgbBarrier *b)
{
	uint32_t my_phase;

	pthread_mutex_lock(&b->mu);
	my_phase = b->phase;
	b->arrived++;
	if (b->arrived == b->target)
	{
		b->arrived = 0u;
		b->phase++;
		pthread_cond_broadcast(&b->cv);
	}
	else
	{
		while (b->phase == my_phase)
			pthread_cond_wait(&b->cv, &b->mu);
	}
	pthread_mutex_unlock(&b->mu);
}

static bool
test_now_ns(uint64_t *out_ns)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return false;
	*out_ns = (uint64_t) ts.tv_sec * PGB_NS_PER_SEC + (uint64_t) ts.tv_nsec;
	return true;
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
	PGB_CHECK(pgb_slot_is_quiescent(slot));
	slot->rule_id = rule_id;
	slot->key = key;
	slot->max_concurrency = max_concurrency;
	slot->max_qps = max_qps;
	slot->burst = burst;
	slot->shadow = shadow;
	slot->in_use = true;
	(void) pgb_slot_activate(slot);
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
 * 1. Layout, Cacheline Separation, Evaluation Pinning, and Telemetry
 * -------------------------------------------------------------------------
 */
static void
test_layout_and_helpers(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         gen;
	uint64_t         tat_before;
	uint64_t         hits;
	uint64_t         rejects;
	uint64_t         shadows;

	PGB_CHECK(sizeof(PgbRuleKey) == 16u);
	PGB_CHECK(sizeof(PgbRuleSlot) == 2u * PGB_CACHELINE_SIZE);
	PGB_CHECK(offsetof(PgbRuleSlot, active_state) == PGB_CACHELINE_SIZE);
	PGB_CHECK((offsetof(PgbRuleSlot, active_state) % PGB_CACHELINE_SIZE) == 0u);
	PGB_CHECK(offsetof(PgbRuleSlot, eval_state) >= PGB_CACHELINE_SIZE);
	PGB_CHECK(offsetof(PgbRuleSlot, eval_state) + sizeof(pgb_atomic_u64) <=
			  2u * PGB_CACHELINE_SIZE);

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

	/*
	 * Verify mutually exclusive decision telemetry (allows, rejects, shadows)
	 * and that pgb_slot_reset_stats preserves active_count, rule_gen, gcra_tat_ns.
	 */
	setup_slot(&slot, 1u, (PgbRuleKey){ 42, 0u, 0u }, 1, 10, 1, false);
	gen = pgb_slot_rule_gen(&slot);
	spec = spec_from_slot(&slot, 0u);
	PGB_CHECK(pgb_spec_needs_clock(&spec));

	/* 1 ALLOW */
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	/* 1 REJECT */
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	/* 1 SHADOW */
	ar = pgb_try_acquire(&slot, &spec, true, true, 1000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.slot_acquired);

	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	PGB_CHECK(pgb_slot_allows(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 3ULL);

	pgb_slot_read_stats(&slot, &hits, &rejects, &shadows);
	PGB_CHECK(hits == 3ULL && rejects == 1ULL && shadows == 1ULL);
	PGB_CHECK(hits == pgb_slot_allows(&slot) + rejects + shadows);

	tat_before = pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns);
	PGB_CHECK(tat_before != 0ULL);

	pgb_slot_reset_stats(&slot);
	pgb_slot_read_stats(&slot, &hits, &rejects, &shadows);
	PGB_CHECK(hits == 0ULL && rejects == 0ULL && shadows == 0ULL);
	PGB_CHECK(pgb_slot_allows(&slot) == 0ULL);
	/* Critical invariant: active_count, rule_gen, and gcra_tat_ns MUST remain exact! */
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	PGB_CHECK(pgb_slot_rule_gen(&slot) == gen);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_before);

	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_unpack_eval_pins(pgb_atomic_load_acquire_u64(&slot.eval_state)) == 0u);
}

static void
test_eval_pin_and_quiescent_lifecycle(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         gen1;
	uint64_t         gen_ret;
	uint64_t         gen2;
	uint64_t         es;
	uint64_t         tat_before;

	/* Freshly initialized slot is retired & quiescent. */
	pgb_slot_init(&slot);
	PGB_CHECK(pgb_slot_is_quiescent(&slot));

	slot.rule_id = 1u;
	slot.key = (PgbRuleKey){ 777, 0u, 0u };
	slot.max_concurrency = 2;
	slot.max_qps = 10;
	slot.burst = 2;
	slot.shadow = false;
	slot.in_use = true;
	gen1 = pgb_slot_activate(&slot);
	PGB_CHECK(gen1 == 1ULL);
	PGB_CHECK(!pgb_slot_is_quiescent(&slot));

	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	tat_before = pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns);
	PGB_CHECK(tat_before > 0ULL);

	/* Simulate an active evaluator pin before retiring the slot. */
	pgb_atomic_store_release_u64(&slot.eval_state,
								 pgb_pack_eval_state(gen1, false, 1u));

	/* pgb_slot_retire() MUST clear in_use automatically. */
	gen_ret = pgb_slot_retire(&slot);
	PGB_CHECK(!slot.in_use);
	PGB_CHECK(gen_ret > gen1);

	/* Retired bit must be set while preserving active eval_pins == 1. */
	es = pgb_atomic_load_acquire_u64(&slot.eval_state);
	PGB_CHECK(pgb_unpack_eval_retired(es));
	PGB_CHECK(pgb_unpack_eval_pins(es) == 1u);
	PGB_CHECK(!pgb_slot_is_quiescent(&slot));

	/* Retire must NOT wipe gcra_tat_ns or counters while pinned. */
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_before);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);

	/* Any new evaluator or releaser on retired slot fails cleanly without mutating. */
	ar = pgb_try_acquire(&slot, &spec, false, true, 2000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.stale_gen && !ar.slot_acquired);
	PGB_CHECK(!pgb_release(&slot, gen1));
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_before);

	/* Once the pinned evaluator finishes and unpins, slot becomes quiescent. */
	pgb_atomic_store_release_u64(&slot.eval_state,
								 pgb_pack_eval_state(gen1, true, 0u));
	PGB_CHECK(pgb_slot_is_quiescent(&slot));

	/* Reactivating a quiescent slot clears stats & gcra_tat_ns cleanly. */
	slot.rule_id = 2u;
	slot.in_use = true;
	gen2 = pgb_slot_activate(&slot);
	PGB_CHECK(gen2 > gen_ret);
	PGB_CHECK(!pgb_slot_is_quiescent(&slot));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_slot_allows(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_shadows(&slot) == 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);

	/* Old generation release must not affect the reactivated slot. */
	PGB_CHECK(!pgb_release(&slot, gen1));
}

/*
 * Deterministic two-thread rendezvous holding a real eval_state pin across
 * pgb_slot_retire() -> wait for quiescence -> pgb_slot_activate() (H2 / L11).
 */
typedef struct PinRendezvousState
{
	PgbRuleSlot     slot;
	uint64_t        gen1;
	pthread_mutex_t mu;
	pthread_cond_t  cv;
	bool            pinned;
	bool            retired;
} PinRendezvousState;

static void *
pin_rendezvous_eval_fn(void *arg)
{
	PinRendezvousState *st = (PinRendezvousState *) arg;
	uint64_t            cur;
	uint64_t            next;
	uint32_t            pins;
	uint32_t            exp_tag;

	exp_tag = (uint32_t) st->gen1;

	/* Acquire real evaluator pin via CAS on eval_state. */
	cur = pgb_atomic_load_acquire_u64(&st->slot.eval_state);
	for (;;)
	{
		PGB_CHECK(pgb_unpack_eval_gen_tag(cur) == exp_tag &&
				  !pgb_unpack_eval_retired(cur));
		pins = pgb_unpack_eval_pins(cur);
		next = pgb_pack_eval_state((uint64_t) exp_tag, false, pins + 1u);
		if (pgb_atomic_cas_u64(&st->slot.eval_state, &cur, next))
			break;
	}

	/* Notify control plane that pin is held, then wait until retired. */
	pthread_mutex_lock(&st->mu);
	st->pinned = true;
	pthread_cond_signal(&st->cv);
	while (!st->retired)
		pthread_cond_wait(&st->cv, &st->mu);
	pthread_mutex_unlock(&st->mu);

	/*
	 * Simulate in-flight retired evaluator finishing writes to gcra_tat_ns and
	 * counters BEFORE unpinning; control plane must wait until unpin completes!
	 */
	pgb_atomic_store_relaxed_u64(&st->slot.gcra_tat_ns, 0x123456789ULL);
	pgb_atomic_fetch_add_u64(&st->slot.allows_total, 7ULL);
	pgb_atomic_fetch_add_u64(&st->slot.rejects_total, 3ULL);

	/* Release evaluator pin preserving retired bit via acq_rel CAS. */
	cur = pgb_atomic_load_acquire_u64(&st->slot.eval_state);
	for (;;)
	{
		PGB_CHECK(pgb_unpack_eval_retired(cur));
		pins = pgb_unpack_eval_pins(cur);
		PGB_CHECK(pins >= 1u);
		next = (cur & ~PGB_EVAL_PIN_MASK) |
			   ((uint64_t) (pins - 1u) & PGB_EVAL_PIN_MASK);
		if (pgb_atomic_cas_u64(&st->slot.eval_state, &cur, next))
			break;
	}

	return NULL;
}

static void
test_eval_pin_deterministic_rendezvous(void)
{
	PinRendezvousState st;
	pthread_t          eval_thr;
	PgbRuleSpec        old_spec;
	PgbAcquireResult   ar;
	uint64_t           gen2;
	struct timespec    spin_ts;

	memset(&st, 0, sizeof(st));
	PGB_CHECK(pthread_mutex_init(&st.mu, NULL) == 0);
	PGB_CHECK(pthread_cond_init(&st.cv, NULL) == 0);

	setup_slot(&st.slot, 50u, (PgbRuleKey){ 888, 0u, 0u }, 2, 10, 2, false);
	st.gen1 = pgb_slot_rule_gen(&st.slot);
	old_spec = spec_from_slot(&st.slot, 0u);

	PGB_CHECK(pthread_create(&eval_thr, NULL, pin_rendezvous_eval_fn, &st) == 0);

	/* Wait until evaluator definitely holds pin == 1. */
	pthread_mutex_lock(&st.mu);
	while (!st.pinned)
		pthread_cond_wait(&st.cv, &st.mu);
	pthread_mutex_unlock(&st.mu);

	/* Retire slot while pinned -> MUST NOT be quiescent yet! */
	(void) pgb_slot_retire(&st.slot);
	PGB_CHECK(!st.slot.in_use);
	PGB_CHECK(!pgb_slot_is_quiescent(&st.slot));

	/* Concurrent new arrival on retired slot fails open immediately. */
	ar = pgb_try_acquire(&st.slot, &old_spec, false, true, 1000000000ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.stale_gen && !ar.slot_acquired);

	/* Allow pinned evaluator to finish writes and unpin. */
	pthread_mutex_lock(&st.mu);
	st.retired = true;
	pthread_cond_signal(&st.cv);
	pthread_mutex_unlock(&st.mu);

	/* Poll with bounded monotonic deadline until quiescence is observed. */
	{
		uint64_t start_ns = 0ULL;
		uint64_t now_ns = 0ULL;
		uint64_t deadline_ns;

		PGB_CHECK(test_now_ns(&start_ns));
		deadline_ns = start_ns + 5ULL * PGB_NS_PER_SEC;
		spin_ts.tv_sec = 0;
		spin_ts.tv_nsec = 10000L;
		while (!pgb_slot_is_quiescent(&st.slot))
		{
			PGB_CHECK(test_now_ns(&now_ns));
			if (now_ns >= deadline_ns)
			{
				fprintf(stderr,
						"TIMEOUT waiting for quiescence: eval_state=0x%016" PRIx64 "\n",
						pgb_atomic_load_acquire_u64(&st.slot.eval_state));
				PGB_CHECK(false);
			}
			nanosleep(&spin_ts, NULL);
		}
	}

	/* Verify retired writes completed prior to quiescence, then reactivate. */
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.slot.gcra_tat_ns) == 0x123456789ULL);
	PGB_CHECK(pgb_slot_allows(&st.slot) == 7ULL);
	PGB_CHECK(pgb_slot_rejects(&st.slot) == 3ULL);

	st.slot.rule_id = 51u;
	st.slot.in_use = true;
	gen2 = pgb_slot_activate(&st.slot);
	PGB_CHECK(gen2 > st.gen1);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.slot.gcra_tat_ns) == 0ULL);
	PGB_CHECK(pgb_slot_hits(&st.slot) == 0ULL);
	PGB_CHECK(pgb_slot_active_count(&st.slot) == 0u);

	PGB_CHECK(pthread_join(eval_thr, NULL) == 0);
	pthread_cond_destroy(&st.cv);
	pthread_mutex_destroy(&st.mu);
}

/*
 * Live production pgb_try_acquire() + pgb_release() contention against
 * repeated pgb_slot_retire() -> quiescence -> pgb_slot_activate() cycles.
 * Exercises real eval_state pinning through production code paths and proves
 * zero post-quiescence mutations of gcra_tat_ns or telemetry counters.
 */
#define LIVE_PIN_WORKERS 8u
#define LIVE_PIN_CYCLES  80u

typedef struct LivePinState
{
	PgbRuleSlot    slot;
	pgb_atomic_u64 active_gen;
	pgb_atomic_u32 stop;
} LivePinState;

static void *
live_pin_worker_fn(void *arg)
{
	LivePinState    *st = (LivePinState *) arg;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	uint64_t         gen;
	uint64_t         now_ns;
	bool             clock_ok;

	spec.key = (PgbRuleKey){ 889, 0u, 0u };
	spec.slot_idx = 0u;
	spec.rule_id = 52u;
	spec.max_concurrency = 4;
	spec.max_qps = 1000000;
	spec.burst = 1000;
	spec.shadow = false;

	while (pgb_atomic_load_acquire_u32(&st->stop) == 0u)
	{
		gen = pgb_atomic_load_acquire_u64(&st->active_gen);
		if (gen == 0ULL)
			continue;
		spec.rule_gen = gen;
		now_ns = 0ULL;
		clock_ok = test_now_ns(&now_ns);
		ar = pgb_try_acquire(&st->slot, &spec, false, clock_ok, now_ns, false);
		if (ar.slot_acquired)
			(void) pgb_release(&st->slot, gen);
	}
	return NULL;
}

static void
test_eval_pin_live_try_acquire_retire(void)
{
	LivePinState    st;
	pthread_t       workers[LIVE_PIN_WORKERS];
	uint32_t        i;
	uint32_t        cyc;
	uint64_t        gen;
	uint64_t        start_ns;
	uint64_t        now_ns;
	uint64_t        deadline_ns;
	uint64_t        q_tat;
	uint64_t        q_hits;
	uint64_t        q_rej;
	uint64_t        q_shd;
	uint64_t        c_hits;
	uint64_t        c_rej;
	uint64_t        c_shd;
	struct timespec spin_ts;

	memset(&st, 0, sizeof(st));
	pgb_slot_init(&st.slot);
	pgb_atomic_init_u64(&st.active_gen, 0ULL);
	pgb_atomic_init_u32(&st.stop, 0u);
	spin_ts.tv_sec = 0;
	spin_ts.tv_nsec = 20000L;

	for (i = 0u; i < LIVE_PIN_WORKERS; i++)
		PGB_CHECK(pthread_create(&workers[i], NULL, live_pin_worker_fn, &st) == 0);

	for (cyc = 0u; cyc < LIVE_PIN_CYCLES; cyc++)
	{
		PGB_CHECK(pgb_slot_is_quiescent(&st.slot));
		st.slot.rule_id = 52u;
		st.slot.key = (PgbRuleKey){ 889, 0u, 0u };
		st.slot.max_concurrency = 4;
		st.slot.max_qps = 1000000;
		st.slot.burst = 1000;
		st.slot.shadow = false;
		st.slot.in_use = true;
		gen = pgb_slot_activate(&st.slot);
		pgb_atomic_store_release_u64(&st.active_gen, gen);

		/* Wait until real production pgb_try_acquire() traffic hits this gen. */
		start_ns = 0ULL;
		PGB_CHECK(test_now_ns(&start_ns));
		deadline_ns = start_ns + 5ULL * PGB_NS_PER_SEC;
		while (pgb_slot_hits(&st.slot) < 4ULL)
		{
			now_ns = 0ULL;
			PGB_CHECK(test_now_ns(&now_ns));
			PGB_CHECK(now_ns < deadline_ns);
			nanosleep(&spin_ts, NULL);
		}

		/* Retire while 8 workers actively hammer pgb_try_acquire / pgb_release. */
		(void) pgb_slot_retire(&st.slot);

		/* Bounded wait for production evaluators/releasers to drain pins to 0. */
		start_ns = 0ULL;
		PGB_CHECK(test_now_ns(&start_ns));
		deadline_ns = start_ns + 5ULL * PGB_NS_PER_SEC;
		while (!pgb_slot_is_quiescent(&st.slot))
		{
			now_ns = 0ULL;
			PGB_CHECK(test_now_ns(&now_ns));
			if (now_ns >= deadline_ns)
			{
				fprintf(stderr,
						"TIMEOUT waiting for live quiescence (cycle %u): eval_state=0x%016" PRIx64 "\n",
						cyc, pgb_atomic_load_acquire_u64(&st.slot.eval_state));
				PGB_CHECK(false);
			}
			nanosleep(&spin_ts, NULL);
		}

		/*
		 * While workers still carry the stale `active_gen`, assert ZERO
		 * post-quiescence mutations of gcra_tat_ns or telemetry counters.
		 */
		q_tat = pgb_atomic_load_relaxed_u64(&st.slot.gcra_tat_ns);
		pgb_slot_read_stats(&st.slot, &q_hits, &q_rej, &q_shd);
		nanosleep(&spin_ts, NULL);
		PGB_CHECK(pgb_slot_is_quiescent(&st.slot));
		PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.slot.gcra_tat_ns) == q_tat);
		pgb_slot_read_stats(&st.slot, &c_hits, &c_rej, &c_shd);
		PGB_CHECK(c_hits == q_hits && c_rej == q_rej && c_shd == q_shd);
	}

	pgb_atomic_store_release_u32(&st.stop, 1u);
	for (i = 0u; i < LIVE_PIN_WORKERS; i++)
		PGB_CHECK(pthread_join(workers[i], NULL) == 0);

	PGB_CHECK(pgb_slot_active_count(&st.slot) == 0u);
	PGB_CHECK(pgb_slot_is_quiescent(&st.slot));
}

/* -------------------------------------------------------------------------
 * 2. Matcher Precedence, present_mask, Typed Init, Retired Skip, Truncation
 * -------------------------------------------------------------------------
 */
static void
test_matcher_precedence_all_8_levels(void)
{
	PgbRuleSlot        slots[8];
	PgbLocalSnapshot   snap;
	PgbRuleSpec        typed_entries[16];
	int32_t            typed_buckets[32];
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

	/* Exercise stack-allocated typed initialization (M4). */
	PGB_CHECK(pgb_snapshot_bucket_cap(16u) == 32u);
	PGB_CHECK(pgb_snapshot_init_typed(&snap, typed_entries, 16u,
									  typed_buckets, 32u));

	lookup = (PgbRuleKey){ q, d, r };

	/* Remove highest-precedence rule one by one and assert exact fallback. */
	for (i = 0u; i < 8u; i++)
	{
		PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 8u, (uint64_t) (i + 1u)));
		PGB_CHECK(snap.cached_epoch == (uint64_t) (i + 1u));
		PGB_CHECK(snap.rule_count == 8u - i);

		hit = pgb_match(&snap, lookup);
		PGB_CHECK(hit != NULL);
		PGB_CHECK(hit->rule_id == 100u + i);
		PGB_CHECK(hit->slot_idx == i);

		/* Retire clears in_use automatically (M1). */
		(void) pgb_slot_retire(&slots[i]);
		PGB_CHECK(!slots[i].in_use);

		/*
		 * Even if a buggy caller left in_use=true on a retired eval_state,
		 * pgb_snapshot_rebuild() MUST still skip it so it cannot mask fallback!
		 */
		if (i == 0u)
		{
			slots[0].in_use = true;
			PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 8u, 99ULL));
			hit = pgb_match(&snap, lookup);
			PGB_CHECK(hit != NULL && hit->rule_id == 101u);
			slots[0].in_use = false;
		}
	}

	/* All 8 removed => empty snapshot => NULL. */
	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 8u, 9ULL));
	PGB_CHECK(snap.rule_count == 0u);
	PGB_CHECK(snap.present_mask == 0u);
	PGB_CHECK(pgb_match(&snap, lookup) == NULL);
}

static void
test_matcher_present_mask_and_wildcards(void)
{
	PgbRuleSlot        slots[16];
	PgbLocalSnapshot   snap;
	size_t             need;
	void              *raw_alloc;
	const PgbRuleSpec *hit;
	uint32_t           i;

	for (i = 0u; i < 16u; i++)
		pgb_slot_init(&slots[i]);

	/*
	 * Use malloc-backed untyped storage offset by +1 byte to verify unaligned
	 * caller buffer handling while strictly complying with C99 effective-type
	 * rules (M13).
	 */
	need = pgb_snapshot_required_bytes(16u);
	raw_alloc = malloc(need + 1u);
	PGB_CHECK(raw_alloc != NULL);
	PGB_CHECK(pgb_snapshot_init(&snap, (uint8_t *) raw_alloc + 1u, need, 16u));

	/* Only (q, 0, 0) configured => present_mask == (1 << 3). */
	setup_slot(&slots[0], 1u, (PgbRuleKey){ INT64_MIN, 0u, 0u }, 0, -1, 0, false);
	setup_slot(&slots[1], 2u, (PgbRuleKey){ INT64_MAX, 0u, 0u }, 5, -1, 0, false);
	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 16u, 1ULL));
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
	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 16u, 2ULL));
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
	(void) pgb_slot_retire(&slots[5]);
	PGB_CHECK(pgb_slot_is_quiescent(&slots[5]));
	slots[5].in_use = true;
	(void) pgb_slot_activate(&slots[5]);
	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, 16u, 3ULL));
	hit = pgb_match(&snap, (PgbRuleKey){ 0, 100u, 200u });
	PGB_CHECK(hit != NULL && hit->rule_id == 99u && hit->max_concurrency == 42 && hit->shadow);

	free(raw_alloc);
}

static void
test_matcher_collisions_and_init_edges(void)
{
	PgbRuleSlot       *slots;
	void              *slots_mem;
	PgbLocalSnapshot   snap;
	PgbLocalSnapshot   small_snap;
	PgbRuleSpec        small_entries[16];
	int32_t            small_buckets[32];
	size_t             need;
	void              *buf;
	const PgbRuleSpec *hit;
	uint32_t           i;
	const uint32_t     n = PGB_DEFAULT_MAX_RULES;

	/* Init & typed-init edge cases */
	PGB_CHECK(pgb_snapshot_bucket_cap(0u) == 0u);
	PGB_CHECK(pgb_snapshot_bucket_cap(PGB_MAX_RULES_LIMIT + 1u) == 0u);
	PGB_CHECK(pgb_snapshot_bucket_cap(1u) == 32u);
	PGB_CHECK(pgb_snapshot_bucket_cap(PGB_MAX_RULES_LIMIT) == PGB_MAX_RULES_LIMIT * 2u);
	PGB_CHECK(pgb_snapshot_required_bytes(0u) == 0u);
	PGB_CHECK(pgb_snapshot_required_bytes(PGB_MAX_RULES_LIMIT + 1u) == 0u);
	PGB_CHECK(!pgb_snapshot_init(NULL, (void *) 1, 1024u, 16u));
	PGB_CHECK(!pgb_snapshot_init(&snap, NULL, 1024u, 16u));
	PGB_CHECK(!pgb_snapshot_init(&snap, &slots, 4u, 16u)); /* too small */
	PGB_CHECK(!pgb_snapshot_init_typed(NULL, small_entries, 16u, small_buckets, 32u));
	PGB_CHECK(!pgb_snapshot_init_typed(&small_snap, NULL, 16u, small_buckets, 32u));
	PGB_CHECK(!pgb_snapshot_init_typed(&small_snap, small_entries, 16u, NULL, 32u));
	PGB_CHECK(!pgb_snapshot_init_typed(&small_snap, small_entries, 16u, small_buckets, 16u));
	PGB_CHECK(!pgb_snapshot_init_typed(&small_snap, small_entries, 16u, small_buckets, 48u));
	PGB_CHECK(!pgb_snapshot_rebuild(NULL, NULL, 0u, 1ULL));
	PGB_CHECK(pgb_match(NULL, (PgbRuleKey){ 1, 1u, 1u }) == NULL);

	/* Allocate cacheline-aligned PgbRuleSlot array via posix_memalign (M13). */
	slots_mem = NULL;
	PGB_CHECK(posix_memalign(&slots_mem, PGB_CACHELINE_SIZE,
							 (size_t) n * sizeof(PgbRuleSlot)) == 0);
	PGB_CHECK(slots_mem != NULL);
	PGB_CHECK(((uintptr_t) slots_mem % PGB_CACHELINE_SIZE) == 0u);
	memset(slots_mem, 0, (size_t) n * sizeof(PgbRuleSlot));
	slots = (PgbRuleSlot *) slots_mem;

	for (i = 0u; i < n; i++)
	{
		PgbRuleKey k;

		k.query_id = (int64_t) ((i + 1u) * 2654435761ULL);
		k.db_oid = (i % 7u == 0u) ? 0u : (1000u + (i % 13u));
		k.role_oid = (i % 5u == 0u) ? 0u : (2000u + (i % 11u));
		setup_slot(&slots[i], i + 1u, k, (int32_t) (i % 32u), -1, 0, false);
	}

	/* Truncated snapshot (17 active rules into max_rules=16) returns false & epoch=0 (L6). */
	PGB_CHECK(pgb_snapshot_init_typed(&small_snap, small_entries, 16u,
									  small_buckets, 32u));
	PGB_CHECK(!pgb_snapshot_rebuild(&small_snap, slots, 17u, 77ULL));
	PGB_CHECK(small_snap.cached_epoch == 0ULL);
	PGB_CHECK(small_snap.rule_count == 16u);
	/* Exact fit (16 active rules into max_rules=16) succeeds. */
	PGB_CHECK(pgb_snapshot_rebuild(&small_snap, slots, 16u, 78ULL));
	PGB_CHECK(small_snap.cached_epoch == 78ULL);
	PGB_CHECK(small_snap.rule_count == 16u);

	need = pgb_snapshot_required_bytes(n);
	buf = malloc(need);
	PGB_CHECK(buf != NULL);
	PGB_CHECK(pgb_snapshot_init(&snap, buf, need, n));
	PGB_CHECK(snap.bucket_cap == n * 2u);

	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, n, 42ULL));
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
			(void) pgb_slot_retire(&slots[i]);
		}
		else
		{
			slots[i].max_concurrency = 999;
		}
	}

	PGB_CHECK(pgb_snapshot_rebuild(&snap, slots, n, 43ULL));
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
	free(slots_mem);
}

/* -------------------------------------------------------------------------
 * 3. Concurrency Limiter, Shadow Mode, Ledger Full, Stale Gen & No Underflow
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
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	PGB_CHECK(ar.reason == PGB_REASON_CONCURRENCY);
	PGB_CHECK(!ar.slot_acquired && !ar.stale_gen);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_slot_allows(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 1ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);

	/* Global shadow overrides enforce trip and tracks live active_count. */
	ar = pgb_try_acquire(&slot, &spec, true, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW);
	PGB_CHECK(ar.reason == PGB_REASON_CONCURRENCY);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 2ULL);
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* 3b: Concurrency limit N = 3 (enforce). */
	setup_slot(&slot, 11u, (PgbRuleKey){ 124, 0u, 0u }, 3, -1, 0, false);
	spec = spec_from_slot(&slot, 0u);
	gen = spec.rule_gen;

	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 3u);

	/* 4th & 5th reject immediately. */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && !ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 3u);
	PGB_CHECK(pgb_slot_allows(&slot) == 3ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 5ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 2ULL);

	/* Release 1 -> next acquire succeeds. */
	PGB_CHECK(pgb_release(&slot, gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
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
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_shadows(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_allows(&slot) == 2ULL);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* 3rd & 4th exceed limit -> SHADOW, still track active_count accurately! */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW &&
			  ar.reason == PGB_REASON_CONCURRENCY && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 4u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 2ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 4ULL);

	/* Release 1 -> active_count=3 (still >= 2), so next acquire is STILL SHADOW. */
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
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
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
}

static void
test_concurrency_ledger_full(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      spec;
	PgbAcquireResult ar;
	const uint64_t   sec = PGB_NS_PER_SEC;

	/* M1 enforce mode: ledger_full rejects without acquiring slot or burning GCRA. */
	setup_slot(&slot, 14u, (PgbRuleKey){ 127, 0u, 0u }, 5, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 10ULL * sec, true);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	PGB_CHECK(ar.reason == PGB_REASON_CONCURRENCY);
	PGB_CHECK(!ar.slot_acquired && !ar.stale_gen);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_slot_allows(&slot) == 0ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_rejects(&slot) == 1ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);

	/* M1 shadow mode: skips slot acquire (no leak), still counts shadow violation. */
	setup_slot(&slot, 15u, (PgbRuleKey){ 128, 0u, 0u }, 2, -1, 0, true);
	spec = spec_from_slot(&slot, 0u);
	/* 1 active holder (< 2): ledger_full -> ALLOW, slot_acquired = false. */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, true);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 0ULL);

	/* 2 active holders (>= 2): ledger_full -> SHADOW, slot_acquired = false! */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, true);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW &&
			  ar.reason == PGB_REASON_CONCURRENCY && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);

	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* QPS-only rule (max_concurrency = -1) is unaffected by ledger_full. */
	setup_slot(&slot, 16u, (PgbRuleKey){ 129, 0u, 0u }, -1, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 10ULL * sec, true);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	ar = pgb_try_acquire(&slot, &spec, false, true, 10ULL * sec, true);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
}

static void
test_concurrency_stale_gen_and_same_gen_dup_release(void)
{
	PgbRuleSlot      slot;
	PgbRuleSpec      old_spec;
	PgbRuleSpec      new_spec;
	PgbAcquireResult ar;
	PgbSlotLedger    ledger_a;
	PgbSlotLedger    ledger_b;
	PgbLedgerEntry   ent;
	uint64_t         old_gen;
	uint64_t         new_gen;

	setup_slot(&slot, 20u, (PgbRuleKey){ 500, 0u, 0u }, 2, -1, 0, false);
	old_spec = spec_from_slot(&slot, 0u);
	old_gen = old_spec.rule_gen;

	/* Acquire under old_gen. */
	ar = pgb_try_acquire(&slot, &old_spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Control plane retires and reactivates slot -> advances rule_gen. */
	(void) pgb_slot_retire(&slot);
	PGB_CHECK(!slot.in_use);
	PGB_CHECK(pgb_slot_is_quiescent(&slot));
	slot.in_use = true;
	new_gen = pgb_slot_activate(&slot);
	PGB_CHECK(new_gen != old_gen);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	new_spec = spec_from_slot(&slot, 0u);
	PGB_CHECK(new_spec.rule_gen == new_gen);

	/* Two concurrent same-generation holders acquire under new_gen (L16). */
	pgb_ledger_init(&ledger_a);
	pgb_ledger_init(&ledger_b);

	ar = pgb_try_acquire(&slot, &new_spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push_tagged(&ledger_a, 0u, new_gen, 1u, 0x1111ULL));

	ar = pgb_try_acquire(&slot, &new_spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push_tagged(&ledger_b, 0u, new_gen, 1u, 0x2222ULL));
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Stale worker tries to release old_gen: MUST fail and leave active_count == 2! */
	PGB_CHECK(!pgb_release(&slot, old_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Stale worker tries to acquire with old_spec: fail-open, stale_gen=true, no pollution. */
	ar = pgb_try_acquire(&slot, &old_spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.stale_gen && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/*
	 * Same-generation duplicate-release safety with an active second holder:
	 * Holder A releases once via ledger, then attempts duplicate pop & drain;
	 * Holder B's active lease MUST remain intact (active_count == 1).
	 */
	PGB_CHECK(pgb_ledger_pop_by_cookie(&ledger_a, 0x1111ULL, &ent));
	PGB_CHECK(pgb_release(&slot, ent.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Duplicate release paths on Holder A are no-ops; Holder B stays protected! */
	PGB_CHECK(!pgb_ledger_pop_by_cookie(&ledger_a, 0x1111ULL, &ent));
	PGB_CHECK(pgb_ledger_drain_all(&ledger_a, NULL, NULL) == 0u);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Holder B releases its lease -> active_count == 0. */
	PGB_CHECK(pgb_ledger_pop_by_cookie(&ledger_b, 0x2222ULL, &ent));
	PGB_CHECK(pgb_release(&slot, ent.rule_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);

	/* Double release / extra direct releases MUST NOT underflow uint32! */
	PGB_CHECK(!pgb_release(&slot, new_gen));
	PGB_CHECK(!pgb_release(&slot, new_gen));
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_unpack_eval_pins(pgb_atomic_load_acquire_u64(&slot.eval_state)) == 0u);

	/* NULL / zero-gen defensive guards. */
	PGB_CHECK(!pgb_release(NULL, new_gen));
	PGB_CHECK(!pgb_release(&slot, 0ULL));
	ar = pgb_try_acquire(NULL, &new_spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	ar = pgb_try_acquire(&slot, NULL, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
}

/* -------------------------------------------------------------------------
 * 4. GCRA Smooth QPS, Burst, Ceiling Division, Clock Safety & Overflow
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
		ar = pgb_try_acquire(&slot, &spec, false, true, t, false);
		PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && !ar.slot_acquired);
	}
	/* 6th at same instant rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, true, t, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);

	/* 1ms before emission interval: still rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, true, t + 99ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);

	/* Exactly at t + 100ms: 1 allowed, next rejected. */
	ar = pgb_try_acquire(&slot, &spec, false, true, t + 100ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, t + 100ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 4b: Conservative ceiling division (L1): 3 QPS => emission_ns = 333,333,334 ns. */
	setup_slot(&slot, 34u, (PgbRuleKey){ 304, 0u, 0u }, -1, 3, 1, false);
	spec = spec_from_slot(&slot, 0u);
	t = PGB_NS_PER_SEC;
	ar = pgb_try_acquire(&slot, &spec, false, true, t, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == t + 333333334ULL);
	/* 1ns before ceiling interval (333,333,333ns) MUST reject. */
	ar = pgb_try_acquire(&slot, &spec, false, true, t + 333333333ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
	/* Exactly at ceiling interval (333,333,334ns) MUST allow. */
	ar = pgb_try_acquire(&slot, &spec, false, true, t + 333333334ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* 4c: Sustained steady rate over 10 seconds at 50 QPS, default burst (= 5). */
	setup_slot(&slot, 31u, (PgbRuleKey){ 301, 0u, 0u }, -1, 50, 0, false);
	spec = spec_from_slot(&slot, 0u);
	allowed = 0ULL;
	for (i = 0u; i < 10000u; i++)
	{
		ar = pgb_try_acquire(&slot, &spec, false, true,
							 5000ULL * ms + (uint64_t) i * ms, false);
		if (ar.decision == PGB_DECISION_ALLOW)
			allowed++;
	}
	PGB_CHECK(allowed >= 500ULL && allowed <= 505ULL);

	/* 4d: Strict pacing (burst = 1) at 10 QPS. */
	setup_slot(&slot, 32u, (PgbRuleKey){ 302, 0u, 0u }, -1, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1099ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1100ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* 4e: GCRA shadow mode counts only excess queries in shadows_total. */
	setup_slot(&slot, 33u, (PgbRuleKey){ 303, 0u, 0u }, -1, 10, 2, true);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_SHADOW && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_slot_shadows(&slot) == 1ULL);
	PGB_CHECK(pgb_slot_allows(&slot) == 2ULL);
	PGB_CHECK(pgb_slot_hits(&slot) == 3ULL);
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
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);

	/* Req 2 at t=1000ms: fails GCRA -> MUST roll back concurrency slot cleanly! */
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_QPS && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 1u);
	PGB_CHECK(pgb_unpack_eval_pins(pgb_atomic_load_acquire_u64(&slot.eval_state)) == 0u);

	/* Req 3 at t=1100ms: passes both concurrency (1->2) and GCRA. */
	ar = pgb_try_acquire(&slot, &spec, false, true, 1100ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Req 4 at t=1200ms: fails concurrency BEFORE GCRA -> GCRA token NOT burned! */
	ar = pgb_try_acquire(&slot, &spec, false, true, 1200ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_CONCURRENCY && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 2u);

	/* Release 1 slot; Req 5 at SAME t=1200ms succeeds both concurrency & GCRA! */
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));
	ar = pgb_try_acquire(&slot, &spec, false, true, 1200ULL * ms, false);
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
	uint64_t         tat_saved;
	const uint64_t   ms = 1000000ULL;
	const uint64_t   sec = PGB_NS_PER_SEC;

	setup_slot(&slot, 45u, (PgbRuleKey){ 450, 0u, 0u }, -1, 10, 2, false);
	spec = spec_from_slot(&slot, 0u);

	/* 1. Start at t = 0: works cleanly. */
	ar = pgb_try_acquire(&slot, &spec, false, true, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);

	/* 2. Huge forward jump (+10 years): immediate allow + full burst of 2. */
	ar = pgb_try_acquire(&slot, &spec, false, true, 315360000ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 315360000ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
	ar = pgb_try_acquire(&slot, &spec, false, true, 315360000ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT);
	tat_saved = pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns);

	/* 3. Small backward jitter (-5ms): MUST reject and leave gcra_tat_ns untouched. */
	ar = pgb_try_acquire(&slot, &spec, false, true,
						 315360000ULL * sec - 5ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_saved);

	/* 4. Large stale/delayed caller (-120s, M11): MUST reject and NOT rewind TAT! */
	ar = pgb_try_acquire(&slot, &spec, false, true,
						 (315360000ULL - 120ULL) * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_saved);

	/*
	 * 5. !clock_ok (M11 / L10): seed a non-zero gcra_tat_ns first, release lease,
	 *    invoke !clock_ok, verify gcra_tat_ns is preserved verbatim (not cleared!)
	 *    while concurrency still enforces, then verify QPS resumes once clock_ok!
	 */
	setup_slot(&slot, 49u, (PgbRuleKey){ 454, 0u, 0u }, 1, 10, 1, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 10ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	tat_saved = pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns);
	PGB_CHECK(tat_saved == 10ULL * sec + 100ULL * ms);
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));

	/* !clock_ok fails open on GCRA without clearing or advancing gcra_tat_ns. */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_saved);

	/* Concurrency limit still enforces while !clock_ok. */
	ar = pgb_try_acquire(&slot, &spec, false, false, 0ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_CONCURRENCY && !ar.slot_acquired);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_saved);
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));

	/* Once clock_ok returns before tat_saved, GCRA immediately enforces again! */
	ar = pgb_try_acquire(&slot, &spec, false, true, 10ULL * sec + 50ULL * ms, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT &&
			  ar.reason == PGB_REASON_QPS && !ar.slot_acquired);
	PGB_CHECK(pgb_slot_active_count(&slot) == 0u);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == tat_saved);

	/* At t == tat_saved, GCRA allows cleanly. */
	ar = pgb_try_acquire(&slot, &spec, false, true, tat_saved, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW && ar.slot_acquired);
	PGB_CHECK(pgb_release(&slot, spec.rule_gen));

	/* 6. Near-UINT64_MAX clock value (L1): MUST reject (no no-op saturation bypass!). */
	setup_slot(&slot, 46u, (PgbRuleKey){ 451, 0u, 0u }, -1, 10, 2, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, UINT64_MAX - 50ULL, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);
	ar = pgb_try_acquire(&slot, &spec, false, true, UINT64_MAX, false);
	PGB_CHECK(ar.decision == PGB_DECISION_REJECT && ar.reason == PGB_REASON_QPS);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&slot.gcra_tat_ns) == 0ULL);

	/* 7. Extreme max_qps = INT32_MAX & burst = INT32_MAX: zero overflow! */
	setup_slot(&slot, 47u, (PgbRuleKey){ 452, 0u, 0u }, -1, INT32_MAX, INT32_MAX, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);

	/* Extreme max_qps = 1 & burst = INT32_MAX: burst_window multiplication safe! */
	setup_slot(&slot, 48u, (PgbRuleKey){ 453, 0u, 0u }, -1, 1, INT32_MAX, false);
	spec = spec_from_slot(&slot, 0u);
	ar = pgb_try_acquire(&slot, &spec, false, true, 1000ULL * sec, false);
	PGB_CHECK(ar.decision == PGB_DECISION_ALLOW);
}

/* -------------------------------------------------------------------------
 * 5. Monotonic Log Rate Limiter Unit + 64-Thread Synchronized Oracle (M6 / L9)
 * -------------------------------------------------------------------------
 */
#define LOG_STRESS_THREADS 64u
#define LOG_STRESS_WINDOWS 20u
#define LOG_STRESS_CAP     10u

typedef struct LogStressState
{
	pgb_atomic_u64 window_state;
	pgb_atomic_u64 bucket_allowed[LOG_STRESS_WINDOWS];
	pgb_atomic_u64 backward_ok;
	PgbBarrier     barrier;
} LogStressState;

typedef struct LogWorkerArg
{
	LogStressState *st;
	uint32_t        tid;
} LogWorkerArg;

static void *
log_rate_worker_fn(void *arg)
{
	LogWorkerArg   *wa = (LogWorkerArg *) arg;
	LogStressState *st = wa->st;
	uint32_t        step;
	uint32_t        k;
	uint64_t        prev_seen_sec;
	uint64_t        seen_sec;
	uint64_t        sec;

	prev_seen_sec = 0ULL;
	for (step = 0u; step < LOG_STRESS_WINDOWS; step++)
	{
		sec = 1000ULL + (uint64_t) step;

		/* Phase 1: consume LOG_STRESS_CAP - 1 permits, leaving 1 spare permit. */
		pgb_barrier_wait(&st->barrier);
		if (wa->tid < (LOG_STRESS_CAP - 1u))
		{
			if (pgb_log_rate_allow(&st->window_state, sec, LOG_STRESS_CAP))
				pgb_atomic_fetch_add_u64(&st->bucket_allowed[step], 1ULL);
		}
		seen_sec = pgb_atomic_load_acquire_u64(&st->window_state) >> 16;
		PGB_CHECK(seen_sec >= prev_seen_sec);
		prev_seen_sec = seen_sec;

		/*
		 * Phase 2: while `sec` STILL has spare capacity (9/10 spent), ALL 64
		 * threads probe backward timestamps (`sec - 1` and `1000`); EVERY
		 * backward probe MUST return false without stealing the spare permit!
		 */
		pgb_barrier_wait(&st->barrier);
		if (step > 0u)
		{
			if (pgb_log_rate_allow(&st->window_state, sec - 1ULL, LOG_STRESS_CAP))
				pgb_atomic_fetch_add_u64(&st->backward_ok, 1ULL);
			if (pgb_log_rate_allow(&st->window_state, 1000ULL, LOG_STRESS_CAP))
				pgb_atomic_fetch_add_u64(&st->backward_ok, 1ULL);
		}

		/* Phase 3: all 64 threads race for the 1 remaining permit in `sec`. */
		pgb_barrier_wait(&st->barrier);
		for (k = 0u; k < 4u; k++)
		{
			if (pgb_log_rate_allow(&st->window_state, sec, LOG_STRESS_CAP))
				pgb_atomic_fetch_add_u64(&st->bucket_allowed[step], 1ULL);

			seen_sec = pgb_atomic_load_acquire_u64(&st->window_state) >> 16;
			PGB_CHECK(seen_sec >= prev_seen_sec);
			prev_seen_sec = seen_sec;
		}
	}

	return NULL;
}

static void
test_log_rate_allow_unit_and_stress(void)
{
	pgb_atomic_u64 win;
	LogStressState st;
	pthread_t      threads[LOG_STRESS_THREADS];
	LogWorkerArg   args[LOG_STRESS_THREADS];
	uint64_t       saved;
	uint32_t       i;

	/* Unit tests */
	pgb_atomic_init_u64(&win, 0ULL);
	PGB_CHECK(!pgb_log_rate_allow(NULL, 100ULL, 10u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 100ULL, 0u));

	/* Second 0 edge case (matches initial state 0). */
	PGB_CHECK(pgb_log_rate_allow(&win, 0ULL, 3u));
	PGB_CHECK(pgb_log_rate_allow(&win, 0ULL, 3u));
	PGB_CHECK(pgb_log_rate_allow(&win, 0ULL, 3u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 0ULL, 3u));

	/* Advance to second 10. */
	for (i = 0u; i < 3u; i++)
		PGB_CHECK(pgb_log_rate_allow(&win, 10ULL, 3u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 10ULL, 3u));

	/* Backward timestamps MUST return false and NEVER rewind window_state! */
	saved = pgb_atomic_load_acquire_u64(&win);
	PGB_CHECK(!pgb_log_rate_allow(&win, 9ULL, 3u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 0ULL, 3u));
	PGB_CHECK(pgb_atomic_load_acquire_u64(&win) == saved);

	/*
	 * Adjacent-second backward probe while current second STILL has spare
	 * capacity (9/10 permits spent): sec - 1 must return false without
	 * consuming the spare permit, and sec must then consume the 10th permit.
	 */
	for (i = 0u; i < 9u; i++)
		PGB_CHECK(pgb_log_rate_allow(&win, 20ULL, 10u));
	saved = pgb_atomic_load_acquire_u64(&win);
	PGB_CHECK(saved == ((20ULL << 16) | 9ULL));
	PGB_CHECK(!pgb_log_rate_allow(&win, 19ULL, 10u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 0ULL, 10u));
	PGB_CHECK(pgb_atomic_load_acquire_u64(&win) == saved);
	PGB_CHECK(pgb_log_rate_allow(&win, 20ULL, 10u));
	PGB_CHECK(!pgb_log_rate_allow(&win, 20ULL, 10u));

	/*
	 * Saturation vs truncation oracle:
	 *   - 1ULL << 48 has low-48 bits == 0, so saturating to 2^48 - 1 is
	 *     distinct from truncation (which would produce 0).
	 *   - 16-bit counter saturates at 65535 when max_per_sec > 65535 without
	 *     wrapping to 0.
	 */
	pgb_atomic_store_release_u64(&win, 0ULL);
	PGB_CHECK(pgb_log_rate_allow(&win, 1ULL << 48, 5u));
	PGB_CHECK((pgb_atomic_load_acquire_u64(&win) >> 16) == 0x0000FFFFFFFFFFFFULL);
	PGB_CHECK(!pgb_log_rate_allow(&win, 11ULL, 5u));

	pgb_atomic_store_release_u64(&win, (500ULL << 16) | 65534ULL);
	PGB_CHECK(pgb_log_rate_allow(&win, 500ULL, 100000u));
	PGB_CHECK(pgb_atomic_load_acquire_u64(&win) == ((500ULL << 16) | 65535ULL));
	PGB_CHECK(!pgb_log_rate_allow(&win, 500ULL, 100000u));
	PGB_CHECK(pgb_atomic_load_acquire_u64(&win) == ((500ULL << 16) | 65535ULL));

	/* 64-thread synchronized concurrent rollover + backward-timestamp oracle. */
	memset(&st, 0, sizeof(st));
	pgb_atomic_init_u64(&st.window_state, 0ULL);
	pgb_atomic_init_u64(&st.backward_ok, 0ULL);
	for (i = 0u; i < LOG_STRESS_WINDOWS; i++)
		pgb_atomic_init_u64(&st.bucket_allowed[i], 0ULL);
	pgb_barrier_init(&st.barrier, LOG_STRESS_THREADS);

	for (i = 0u; i < LOG_STRESS_THREADS; i++)
	{
		args[i].st = &st;
		args[i].tid = i;
		PGB_CHECK(pthread_create(&threads[i], NULL, log_rate_worker_fn, &args[i]) == 0);
	}
	for (i = 0u; i < LOG_STRESS_THREADS; i++)
		PGB_CHECK(pthread_join(threads[i], NULL) == 0);

	pgb_barrier_destroy(&st.barrier);

	/* Every single 1-second window must allow strictly <= LOG_STRESS_CAP (and == CAP). */
	for (i = 0u; i < LOG_STRESS_WINDOWS; i++)
	{
		uint64_t b = pgb_atomic_load_relaxed_u64(&st.bucket_allowed[i]);

		PGB_CHECK(b <= LOG_STRESS_CAP);
		PGB_CHECK(b == LOG_STRESS_CAP);
	}
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.backward_ok) == 0ULL);
	PGB_CHECK((pgb_atomic_load_acquire_u64(&st.window_state) >> 16) ==
			  1000ULL + (uint64_t) (LOG_STRESS_WINDOWS - 1u));
}

/* -------------------------------------------------------------------------
 * 6. Slot Ledger Tests (LIFO, Cookie, Subxact Drain, Reparent, Overflow)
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

	/* Overflow attempts fail cleanly without corrupting stack. */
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
	ar = pgb_try_acquire(&slots[0], &specs[0], false, false, 0ULL, false);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 0u, specs[0].rule_gen, 1u));

	ar = pgb_try_acquire(&slots[1], &specs[1], false, false, 0ULL, false);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 1u, specs[1].rule_gen, 2u));

	ar = pgb_try_acquire(&slots[2], &specs[2], false, false, 0ULL, false);
	PGB_CHECK(ar.slot_acquired);
	PGB_CHECK(pgb_ledger_push(&ledger, 2u, specs[2].rule_gen, 3u));

	ar = pgb_try_acquire(&slots[3], &specs[3], false, false, 0ULL, false);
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
 * 7. 64-Thread Concurrency Stress Test (Acquire/Release + GCRA + Quiescent Churn)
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
	pgb_atomic_u64   drain_subxact_calls;
	pgb_atomic_u64   drain_all_calls;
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
	StressState    *st = (StressState *) arg;
	uint32_t        rng = 0xC0FFEE11u;
	uint32_t        idx;
	uint64_t        ep;
	uint64_t        q_tat;
	uint64_t        q_hits;
	uint64_t        q_rej;
	uint64_t        q_shd;
	uint64_t        c_hits;
	uint64_t        c_rej;
	uint64_t        c_shd;
	struct timespec pause_ts;
	struct timespec spin_ts;

	pause_ts.tv_sec = 0;
	pause_ts.tv_nsec = 200000L; /* 200us */
	spin_ts.tv_sec = 0;
	spin_ts.tv_nsec = 50000L;   /* 50us */

	while (pgb_atomic_load_acquire_u32(&st->stop_churner) == 0u)
	{
		/* Churn slots 6..11 (leave static invariant slots 0..5 untouched). */
		idx = 6u + (xorshift32(&rng) % 6u);

		/* Phase A: retire active slot and publish new epoch. */
		pthread_rwlock_wrlock(&st->meta_lock);
		if (st->slots[idx].in_use)
		{
			(void) pgb_slot_retire(&st->slots[idx]);
			ep = pgb_atomic_load_relaxed_u64(&st->global_epoch) + 1ULL;
			pgb_atomic_store_release_u64(&st->global_epoch, ep);
		}
		pthread_rwlock_unlock(&st->meta_lock);

		/* Wait for quiescent slot (eval_pins == 0) before reusing (H2). */
		while (!pgb_slot_is_quiescent(&st->slots[idx]))
		{
			if (pgb_atomic_load_acquire_u32(&st->stop_churner) != 0u)
				return NULL;
			nanosleep(&spin_ts, NULL);
		}

		/*
		 * Verify H2 invariant: once quiescent, no retired evaluator may ever
		 * mutate gcra_tat_ns or telemetry counters on this slot.
		 */
		q_tat = pgb_atomic_load_relaxed_u64(&st->slots[idx].gcra_tat_ns);
		pgb_slot_read_stats(&st->slots[idx], &q_hits, &q_rej, &q_shd);
		PGB_CHECK(q_hits >= q_rej + q_shd);

		nanosleep(&spin_ts, NULL);

		PGB_CHECK(pgb_slot_is_quiescent(&st->slots[idx]));
		PGB_CHECK(pgb_atomic_load_relaxed_u64(&st->slots[idx].gcra_tat_ns) == q_tat);
		pgb_slot_read_stats(&st->slots[idx], &c_hits, &c_rej, &c_shd);
		PGB_CHECK(c_hits == q_hits && c_rej == q_rej && c_shd == q_shd);

		/* Phase B: reactivate quiescent slot with fresh parameters & generation. */
		if ((xorshift32(&rng) & 3u) != 0u)
		{
			pthread_rwlock_wrlock(&st->meta_lock);
			PGB_CHECK(pgb_slot_is_quiescent(&st->slots[idx]));
			st->slots[idx].in_use = true;
			st->slots[idx].max_concurrency = (int32_t) (xorshift32(&rng) % 10u);
			st->slots[idx].max_qps = ((xorshift32(&rng) & 1u) != 0u)
										 ? (int32_t) (20000u + (xorshift32(&rng) % 80000u))
										 : PGB_UNLIMITED;
			st->slots[idx].burst = 16;
			st->slots[idx].shadow = ((xorshift32(&rng) & 1u) != 0u);
			(void) pgb_slot_activate(&st->slots[idx]);
			if ((xorshift32(&rng) & 7u) == 0u)
				pgb_slot_reset_stats(&st->slots[idx]);

			ep = pgb_atomic_load_relaxed_u64(&st->global_epoch) + 1ULL;
			pgb_atomic_store_release_u64(&st->global_epoch, ep);
			pthread_rwlock_unlock(&st->meta_lock);
		}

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
	bool               clock_ok;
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
			PGB_CHECK(pgb_snapshot_rebuild(&snap, st->slots, STRESS_SLOTS, cur_epoch));
			pthread_rwlock_unlock(&st->meta_lock);
		}

		target = xorshift32(&rng) % STRESS_SLOTS;
		key.query_id = (int64_t) (1000u + target);
		key.db_oid = 16384u;
		key.role_oid = 10u + (wa->tid % 4u);

		spec = pgb_match(&snap, key);
		if (spec == NULL)
			continue;

		now_ns = 0ULL;
		clock_ok = pgb_spec_needs_clock(spec) ? test_now_ns(&now_ns) : false;
		ar = pgb_try_acquire(&st->slots[spec->slot_idx], spec, false,
							 clock_ok, now_ns, pgb_ledger_is_full(&ledger));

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
				(void) pgb_release(&st->slots[spec->slot_idx], spec->rule_gen);
			}
			else if ((iter & 31u) == 0u)
			{
				/* Simulate full transaction abort drain (checked before & 7u, L16). */
				(void) pgb_ledger_drain_all(&ledger, stress_release_cb, st);
				pgb_atomic_fetch_add_u64(&st->drain_all_calls, 1ULL);
			}
			else if ((iter & 7u) == 0u)
			{
				/* Simulate SAVEPOINT rollback partial drain. */
				(void) pgb_ledger_drain_subxact(&ledger, subxid,
												stress_release_cb, st);
				pgb_atomic_fetch_add_u64(&st->drain_subxact_calls, 1ULL);
			}
			else if ((iter & 3u) != 0u)
			{
				/* Normal ExecutorEnd cookie-matched release. */
				if (pgb_ledger_pop_by_cookie(&ledger, cookie, &ent))
				{
					(void) pgb_release(&st->slots[ent.slot_idx], ent.rule_gen);
					/* Deliberate wrong-gen release to hammer gen guard under contention. */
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
	PGB_CHECK(((uintptr_t) &st.slots[0] % PGB_CACHELINE_SIZE) == 0u);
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
	pgb_atomic_init_u64(&st.drain_subxact_calls, 0ULL);
	pgb_atomic_init_u64(&st.drain_all_calls, 0ULL);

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

	/* Ensure churner completed at least one cycle before stopping (no startup race). */
	{
		uint64_t        start_ns = 0ULL;
		uint64_t        now_ns = 0ULL;
		uint64_t        deadline_ns;
		struct timespec wait_ts;

		wait_ts.tv_sec = 0;
		wait_ts.tv_nsec = 1000000L; /* 1ms */
		PGB_CHECK(test_now_ns(&start_ns));
		deadline_ns = start_ns + 5ULL * PGB_NS_PER_SEC;
		while (pgb_atomic_load_acquire_u64(&st.churn_bumps) == 0ULL)
		{
			PGB_CHECK(test_now_ns(&now_ns));
			PGB_CHECK(now_ns < deadline_ns);
			nanosleep(&wait_ts, NULL);
		}
	}

	pgb_atomic_store_release_u32(&st.stop_churner, 1u);
	PGB_CHECK(pthread_join(churner, NULL) == 0);

	/* CRITICAL INVARIANT: active_count and eval_pins MUST be 0 on EVERY SLOT! */
	for (i = 0u; i < STRESS_SLOTS; i++)
	{
		uint32_t active = pgb_slot_active_count(&st.slots[i]);
		uint32_t pins = pgb_unpack_eval_pins(
			pgb_atomic_load_acquire_u64(&st.slots[i].eval_state));
		uint64_t hits;
		uint64_t rej;
		uint64_t shd;

		if (active != 0u || pins != 0u)
		{
			fprintf(stderr, "LEAK on slot %u: active_count=%u eval_pins=%u\n",
					i, active, pins);
			PGB_CHECK(active == 0u && pins == 0u);
		}
		pgb_slot_read_stats(&st.slots[i], &hits, &rej, &shd);
		PGB_CHECK(hits >= rej + shd);
	}

	/* Verify exact accounting on static slots 0 and 2, plus L16 drain coverage. */
	PGB_CHECK(pgb_slot_hits(&st.slots[0]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot0_attempts));
	PGB_CHECK(pgb_slot_hits(&st.slots[2]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot2_attempts));
	PGB_CHECK(pgb_slot_rejects(&st.slots[2]) ==
			  pgb_atomic_load_relaxed_u64(&st.slot2_attempts));
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.total_allows) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.total_rejects) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.churn_bumps) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.drain_subxact_calls) > 0ULL);
	PGB_CHECK(pgb_atomic_load_relaxed_u64(&st.drain_all_calls) > 0ULL);

	printf("    [64-thread stress] allows=%" PRIu64 " rejects=%" PRIu64
		   " shadows=%" PRIu64 " stale_gen=%" PRIu64 " gen_bumps=%" PRIu64
		   " drain_sub=%" PRIu64 " drain_all=%" PRIu64 "\n",
		   pgb_atomic_load_relaxed_u64(&st.total_allows),
		   pgb_atomic_load_relaxed_u64(&st.total_rejects),
		   pgb_atomic_load_relaxed_u64(&st.total_shadows),
		   pgb_atomic_load_relaxed_u64(&st.total_stales),
		   pgb_atomic_load_relaxed_u64(&st.churn_bumps),
		   pgb_atomic_load_relaxed_u64(&st.drain_subxact_calls),
		   pgb_atomic_load_relaxed_u64(&st.drain_all_calls));

	pthread_rwlock_destroy(&st.meta_lock);
}

int
main(void)
{
	pgb_atomic_init_u64(&g_assertions, 0ULL);
	printf("Running pgbreaker core test suite...\n");

	RUN_TEST(test_layout_and_helpers);
	RUN_TEST(test_eval_pin_and_quiescent_lifecycle);
	RUN_TEST(test_eval_pin_deterministic_rendezvous);
	RUN_TEST(test_eval_pin_live_try_acquire_retire);
	RUN_TEST(test_matcher_precedence_all_8_levels);
	RUN_TEST(test_matcher_present_mask_and_wildcards);
	RUN_TEST(test_matcher_collisions_and_init_edges);
	RUN_TEST(test_concurrency_trip_limit_and_shadow);
	RUN_TEST(test_concurrency_ledger_full);
	RUN_TEST(test_concurrency_stale_gen_and_same_gen_dup_release);
	RUN_TEST(test_gcra_burst_and_rate_accuracy);
	RUN_TEST(test_gcra_combined_with_concurrency);
	RUN_TEST(test_gcra_clock_jumps_and_overflow);
	RUN_TEST(test_log_rate_allow_unit_and_stress);
	RUN_TEST(test_ledger_lifo_cookie_and_overflow);
	RUN_TEST(test_ledger_subxact_reparent_and_drain_all);
	RUN_TEST(test_stress_64_threads);

	printf("ALL %d CORE TESTS PASSED (%" PRIu64 " assertions, 0 leaks).\n",
		   g_tests_run, pgb_atomic_load_relaxed_u64(&g_assertions));
	return 0;
}
