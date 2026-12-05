/*-------------------------------------------------------------------------
 *
 * pgb_limiter.c
 *    Lock-free CAS concurrency limiter and single-atomic GCRA QPS limiter
 *    for pgbreaker.
 *
 * Zero postgres.h dependency (unless -DPGB_USE_PG_ATOMICS), zero malloc,
 * zero clock reads when max_qps <= 0.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_core.h"

/*
 * Lock-free GCRA check and update on `slot->gcra_tat_ns`.
 *
 * Returns:
 *   0  -> allowed (gcra_tat_ns updated via CAS)
 *   1  -> rate limited (gcra_tat_ns left untouched)
 *  -1  -> slot generation changed mid-flight (stale)
 */
static int
pgb_gcra_try_consume(PgbRuleSlot *slot,
					 const PgbRuleSpec *spec,
					 uint64_t now_ns)
{
	int32_t  eff_qps;
	int32_t  eff_burst;
	uint64_t emission_ns;
	uint64_t burst_window_ns;
	uint64_t dvt_ns;
	uint64_t heal_thresh;
	uint64_t cur_tat;
	uint64_t base;
	uint64_t lag;
	uint64_t new_tat;

	eff_qps = (spec->max_qps > PGB_GCRA_MAX_QPS)
				  ? PGB_GCRA_MAX_QPS
				  : spec->max_qps;
	emission_ns = PGB_NS_PER_SEC / (uint64_t) eff_qps;
	if (emission_ns == 0ULL)
		emission_ns = 1ULL;

	eff_burst = pgb_effective_burst(eff_qps, spec->burst);
	if ((uint64_t) eff_burst > UINT64_MAX / emission_ns)
		burst_window_ns = UINT64_MAX;
	else
		burst_window_ns = (uint64_t) eff_burst * emission_ns;

	/* eff_burst >= 1 guarantees burst_window_ns >= emission_ns. */
	dvt_ns = burst_window_ns - emission_ns;
	heal_thresh = (burst_window_ns > UINT64_MAX - PGB_GCRA_BACKWARD_HEAL_NS)
					  ? UINT64_MAX
					  : (burst_window_ns + PGB_GCRA_BACKWARD_HEAL_NS);

	cur_tat = pgb_atomic_load_acquire_u64(&slot->gcra_tat_ns);
	for (;;)
	{
		if (pgb_atomic_load_acquire_u64(&slot->rule_gen) != spec->rule_gen)
			return -1;

		if (cur_tat <= now_ns)
		{
			base = now_ns;
		}
		else
		{
			lag = cur_tat - now_ns;
			if (lag > heal_thresh)
			{
				/*
				 * Catastrophic backward clock jump (well beyond normal
				 * multi-thread scheduling jitter): heal TAT to now_ns so the
				 * limiter cannot stall indefinitely.
				 */
				base = now_ns;
			}
			else if (lag > dvt_ns)
			{
				return 1;
			}
			else
			{
				base = cur_tat;
			}
		}

		new_tat = (base > UINT64_MAX - emission_ns)
					  ? UINT64_MAX
					  : (base + emission_ns);

		if (pgb_atomic_cas_u64(&slot->gcra_tat_ns, &cur_tat, new_tat))
			return 0;
	}
}

PgbAcquireResult
pgb_try_acquire(PgbRuleSlot *slot,
				const PgbRuleSpec *spec,
				bool global_shadow,
				uint64_t now_ns)
{
	PgbAcquireResult res;
	bool             is_shadow;
	bool             slot_acquired;
	bool             conc_exceeded;
	bool             qps_exceeded;
	uint32_t         exp_tag;
	uint64_t         cur_state;
	uint32_t         cur_tag;
	uint32_t         cur_cnt;
	uint32_t         limit;
	uint64_t         next_state;
	int              gcra_rc;

	res.decision = PGB_DECISION_ALLOW;
	res.reason = PGB_REASON_NONE;
	res.slot_acquired = false;
	res.stale_gen = false;

	if (slot == NULL || spec == NULL || (uint32_t) spec->rule_gen == 0u)
		return res;

	/* Fast 64-bit generation check before touching hot counters. */
	if (pgb_atomic_load_acquire_u64(&slot->rule_gen) != spec->rule_gen)
	{
		res.stale_gen = true;
		return res;
	}

	is_shadow = spec->shadow || global_shadow;
	exp_tag = (uint32_t) spec->rule_gen;
	slot_acquired = false;
	conc_exceeded = false;
	qps_exceeded = false;

	/* ---------------------------------------------------------------------
	 * Phase 1: Concurrency limit (zero clock reads, single 64-bit CAS)
	 * ---------------------------------------------------------------------
	 */
	if (spec->max_concurrency == 0 && !is_shadow)
	{
		/* Immediate circuit-breaker trip in enforce mode (zero CAS). */
		cur_state = pgb_atomic_load_acquire_u64(&slot->active_state);
		if (pgb_unpack_active_gen_tag(cur_state) != exp_tag)
		{
			res.stale_gen = true;
			return res;
		}
		pgb_atomic_fetch_add_u64(&slot->hits_total, 1ULL);
		pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
		res.decision = PGB_DECISION_REJECT;
		res.reason = PGB_REASON_CONCURRENCY;
		return res;
	}

	if (spec->max_concurrency >= 0)
	{
		limit = (uint32_t) spec->max_concurrency;
		cur_state = pgb_atomic_load_acquire_u64(&slot->active_state);

		for (;;)
		{
			cur_tag = pgb_unpack_active_gen_tag(cur_state);
			cur_cnt = pgb_unpack_active_count(cur_state);

			if (cur_tag != exp_tag)
			{
				res.stale_gen = true;
				return res;
			}

			if (cur_cnt >= limit)
			{
				if (!is_shadow)
				{
					pgb_atomic_fetch_add_u64(&slot->hits_total, 1ULL);
					pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
					res.decision = PGB_DECISION_REJECT;
					res.reason = PGB_REASON_CONCURRENCY;
					return res;
				}
				conc_exceeded = true;
			}
			else
			{
				conc_exceeded = false;
			}

			/* Guard against uint32_t wraparound in unbounded shadow mode. */
			if (cur_cnt == UINT32_MAX)
			{
				slot_acquired = false;
				break;
			}

			next_state = pgb_pack_active_state((uint64_t) cur_tag,
											   cur_cnt + 1u);
			if (pgb_atomic_cas_u64(&slot->active_state, &cur_state, next_state))
			{
				slot_acquired = true;
				break;
			}
		}
	}

	/* ---------------------------------------------------------------------
	 * Phase 2: GCRA QPS limit (ONLY evaluated when max_qps > 0)
	 * ---------------------------------------------------------------------
	 */
	if (spec->max_qps > 0)
	{
		gcra_rc = pgb_gcra_try_consume(slot, spec, now_ns);
		if (gcra_rc < 0)
		{
			if (slot_acquired)
				(void) pgb_release(slot, spec->rule_gen);
			res.stale_gen = true;
			return res;
		}
		if (gcra_rc > 0)
		{
			qps_exceeded = true;
			if (!is_shadow)
			{
				if (slot_acquired)
					(void) pgb_release(slot, spec->rule_gen);
				pgb_atomic_fetch_add_u64(&slot->hits_total, 1ULL);
				pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
				res.decision = PGB_DECISION_REJECT;
				res.reason = PGB_REASON_QPS;
				return res;
			}
		}
	}

	/* ---------------------------------------------------------------------
	 * Phase 3: Final accounting (ALLOW or SHADOW)
	 * ---------------------------------------------------------------------
	 */
	pgb_atomic_fetch_add_u64(&slot->hits_total, 1ULL);

	if (is_shadow && (conc_exceeded || qps_exceeded))
	{
		pgb_atomic_fetch_add_u64(&slot->shadows_total, 1ULL);
		res.decision = PGB_DECISION_SHADOW;
		res.reason = conc_exceeded ? PGB_REASON_CONCURRENCY : PGB_REASON_QPS;
		res.slot_acquired = slot_acquired;
		return res;
	}

	res.decision = PGB_DECISION_ALLOW;
	res.reason = PGB_REASON_NONE;
	res.slot_acquired = slot_acquired;
	return res;
}

bool
pgb_release(PgbRuleSlot *slot, uint64_t expected_gen)
{
	uint32_t exp_tag;
	uint64_t cur_state;
	uint32_t cur_tag;
	uint32_t cur_cnt;
	uint64_t next_state;

	if (slot == NULL || (uint32_t) expected_gen == 0u)
		return false;

	/* Full 64-bit generation check prevents wraparound collisions. */
	if (pgb_atomic_load_acquire_u64(&slot->rule_gen) != expected_gen)
		return false;

	exp_tag = (uint32_t) expected_gen;
	cur_state = pgb_atomic_load_acquire_u64(&slot->active_state);

	for (;;)
	{
		cur_tag = pgb_unpack_active_gen_tag(cur_state);
		cur_cnt = pgb_unpack_active_count(cur_state);

		if (cur_tag != exp_tag)
			return false;

		/* Saturating floor: never underflow uint32_t. */
		if (cur_cnt == 0u)
			return false;

		next_state = pgb_pack_active_state((uint64_t) cur_tag, cur_cnt - 1u);
		if (pgb_atomic_cas_u64(&slot->active_state, &cur_state, next_state))
			return true;
	}
}

const char *
pgb_reason_str(PgbReason reason)
{
	switch (reason)
	{
		case PGB_REASON_CONCURRENCY:
			return "concurrency_limit";
		case PGB_REASON_QPS:
			return "qps_limit";
		case PGB_REASON_NONE:
		default:
			return "none";
	}
}
