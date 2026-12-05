/*-------------------------------------------------------------------------
 *
 * pgb_limiter.c
 *    Lock-free single-word atomic CAS concurrency limiter, GCRA QPS limiter,
 *    and monotonic 1-second log rate limiter for pgbreaker.
 *
 * Zero postgres.h dependency (unless -DPGB_USE_PG_ATOMICS), zero malloc,
 * zero clock reads when max_qps <= 0.
 *
 * Copyright (c) 2026, pgbreaker contributors
 *
 *-------------------------------------------------------------------------
 */
#include "pgb_core.h"

#define PGB_LOG_COUNT_MASK 0xFFFFULL
#define PGB_LOG_SEC_SHIFT  16u
#define PGB_LOG_SEC_MAX    0x0000FFFFFFFFFFFFULL

static void
pgb_eval_unpin(PgbRuleSlot *slot)
{
	uint64_t cur;
	uint32_t cur_pins;
	uint64_t next;

	cur = pgb_atomic_load_acquire_u64(&slot->eval_state);
	for (;;)
	{
		cur_pins = pgb_unpack_eval_pins(cur);
		if (cur_pins == 0u)
			return;
		next = (cur & ~PGB_EVAL_PIN_MASK) |
			   ((uint64_t) (cur_pins - 1u) & PGB_EVAL_PIN_MASK);
		if (pgb_atomic_cas_u64(&slot->eval_state, &cur, next))
			return;
	}
}

/*
 * Pin `slot->eval_state` for `expected_gen` so the slot cannot be reused while
 * this evaluator or releaser validates generation and mutates slot atomics.
 *
 * Returns:
 *   1 -> pinned (caller MUST call pgb_eval_unpin(slot))
 *  -1 -> stale generation or slot retired (not pinned)
 *   0 -> pin counter saturated (not pinned, fail-open)
 */
static int
pgb_eval_pin(PgbRuleSlot *slot, uint64_t expected_gen)
{
	uint32_t exp_tag;
	uint64_t cur;
	uint32_t cur_pins;
	uint64_t next;

	exp_tag = (uint32_t) expected_gen;
	cur = pgb_atomic_load_acquire_u64(&slot->eval_state);

	for (;;)
	{
		if (pgb_unpack_eval_gen_tag(cur) != exp_tag ||
			pgb_unpack_eval_retired(cur))
			return -1;

		cur_pins = pgb_unpack_eval_pins(cur);
		if (cur_pins >= (uint32_t) PGB_EVAL_PIN_MASK)
			return 0;

		next = pgb_pack_eval_state((uint64_t) exp_tag, false, cur_pins + 1u);
		if (pgb_atomic_cas_u64(&slot->eval_state, &cur, next))
			break;
	}

	/* Verify full 64-bit generation to guard against 2^32 low-tag wraparound. */
	if (pgb_atomic_load_acquire_u64(&slot->rule_gen) != expected_gen)
	{
		pgb_eval_unpin(slot);
		return -1;
	}

	return 1;
}

/*
 * Saturating release on an already-pinned slot (caller holds eval_state pin
 * for `expected_gen`, preventing slot reuse / 32-bit tag ABA).
 */
static bool
pgb_release_pinned(PgbRuleSlot *slot, uint64_t expected_gen)
{
	uint32_t exp_tag;
	uint64_t cur_state;
	uint32_t cur_tag;
	uint32_t cur_cnt;
	uint64_t next_state;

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

/*
 * Lock-free GCRA check and single-word atomic CAS update on `slot->gcra_tat_ns`.
 *
 * Never rewinds `gcra_tat_ns` backward on stale/delayed timestamps, uses
 * conservative ceiling division for emission_ns, and rejects (instead of
 * saturating to a no-op CAS) if `base + emission_ns` would overflow uint64_t.
 *
 * Returns:
 *   0  -> allowed (gcra_tat_ns advanced via CAS)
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
	uint64_t cur_tat;
	uint64_t base;
	uint64_t lag;
	uint64_t new_tat;

	eff_qps = (spec->max_qps > PGB_GCRA_MAX_QPS)
				  ? PGB_GCRA_MAX_QPS
				  : spec->max_qps;
	/* Conservative ceiling division so non-dividing QPS never overshoots. */
	emission_ns = (PGB_NS_PER_SEC + (uint64_t) eff_qps - 1ULL) /
				  (uint64_t) eff_qps;

	eff_burst = pgb_effective_burst(eff_qps, spec->burst);
	if ((uint64_t) eff_burst > UINT64_MAX / emission_ns)
		burst_window_ns = UINT64_MAX;
	else
		burst_window_ns = (uint64_t) eff_burst * emission_ns;

	/* eff_burst >= 1 guarantees burst_window_ns >= emission_ns. */
	dvt_ns = burst_window_ns - emission_ns;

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
			if (lag > dvt_ns)
				return 1;
			base = cur_tat;
		}

		if (base > UINT64_MAX - emission_ns)
			return 1;

		new_tat = base + emission_ns;
		if (pgb_atomic_cas_u64(&slot->gcra_tat_ns, &cur_tat, new_tat))
			return 0;
	}
}

static PgbAcquireResult
pgb_try_acquire_pinned(PgbRuleSlot *slot,
					   const PgbRuleSpec *spec,
					   bool global_shadow,
					   bool clock_ok,
					   uint64_t now_ns,
					   bool ledger_full)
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

	is_shadow = spec->shadow || global_shadow;
	exp_tag = (uint32_t) spec->rule_gen;
	slot_acquired = false;
	conc_exceeded = false;
	qps_exceeded = false;

	/* ---------------------------------------------------------------------
	 * Phase 1: Concurrency limit (zero clock reads, single-word atomic CAS)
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
		pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
		res.decision = PGB_DECISION_REJECT;
		res.reason = PGB_REASON_CONCURRENCY;
		return res;
	}

	if (spec->max_concurrency > 0 && !is_shadow && ledger_full)
	{
		/*
		 * Cannot track another concurrency lease when the per-backend ledger
		 * is full: reject in enforce mode without acquiring a slot.
		 */
		cur_state = pgb_atomic_load_acquire_u64(&slot->active_state);
		if (pgb_unpack_active_gen_tag(cur_state) != exp_tag)
		{
			res.stale_gen = true;
			return res;
		}
		pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
		res.decision = PGB_DECISION_REJECT;
		res.reason = PGB_REASON_CONCURRENCY;
		return res;
	}

	if (spec->max_concurrency >= 0)
	{
		limit = (uint32_t) spec->max_concurrency;
		cur_state = pgb_atomic_load_acquire_u64(&slot->active_state);

		if (is_shadow && ledger_full)
		{
			/*
			 * Shadow mode with full ledger: skip slot acquisition so
			 * active_count cannot leak, while still recording shadow
			 * violations if active_count >= limit.
			 */
			cur_tag = pgb_unpack_active_gen_tag(cur_state);
			cur_cnt = pgb_unpack_active_count(cur_state);
			if (cur_tag != exp_tag)
			{
				res.stale_gen = true;
				return res;
			}
			conc_exceeded = (cur_cnt >= limit);
			slot_acquired = false;
		}
		else
		{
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
	}

	/* ---------------------------------------------------------------------
	 * Phase 2: GCRA QPS limit (ONLY evaluated when max_qps > 0 && clock_ok)
	 * ---------------------------------------------------------------------
	 */
	if (spec->max_qps > 0 && clock_ok)
	{
		gcra_rc = pgb_gcra_try_consume(slot, spec, now_ns);
		if (gcra_rc < 0)
		{
			if (slot_acquired)
				(void) pgb_release_pinned(slot, spec->rule_gen);
			res.stale_gen = true;
			return res;
		}
		if (gcra_rc > 0)
		{
			qps_exceeded = true;
			if (!is_shadow)
			{
				if (slot_acquired)
					(void) pgb_release_pinned(slot, spec->rule_gen);
				pgb_atomic_fetch_add_u64(&slot->rejects_total, 1ULL);
				res.decision = PGB_DECISION_REJECT;
				res.reason = PGB_REASON_QPS;
				return res;
			}
		}
	}

	/* ---------------------------------------------------------------------
	 * Phase 3: Final accounting (mutually exclusive ALLOW or SHADOW counter)
	 * ---------------------------------------------------------------------
	 */
	if (is_shadow && (conc_exceeded || qps_exceeded))
	{
		pgb_atomic_fetch_add_u64(&slot->shadows_total, 1ULL);
		res.decision = PGB_DECISION_SHADOW;
		res.reason = conc_exceeded ? PGB_REASON_CONCURRENCY : PGB_REASON_QPS;
		res.slot_acquired = slot_acquired;
		return res;
	}

	pgb_atomic_fetch_add_u64(&slot->allows_total, 1ULL);
	res.decision = PGB_DECISION_ALLOW;
	res.reason = PGB_REASON_NONE;
	res.slot_acquired = slot_acquired;
	return res;
}

PgbAcquireResult
pgb_try_acquire(PgbRuleSlot *slot,
				const PgbRuleSpec *spec,
				bool global_shadow,
				bool clock_ok,
				uint64_t now_ns,
				bool ledger_full)
{
	PgbAcquireResult res;
	int              pin_rc;

	res.decision = PGB_DECISION_ALLOW;
	res.reason = PGB_REASON_NONE;
	res.slot_acquired = false;
	res.stale_gen = false;

	if (slot == NULL || spec == NULL || (uint32_t) spec->rule_gen == 0u)
		return res;

	pin_rc = pgb_eval_pin(slot, spec->rule_gen);
	if (pin_rc < 0)
	{
		res.stale_gen = true;
		return res;
	}
	if (pin_rc == 0)
		return res;

	res = pgb_try_acquire_pinned(slot, spec, global_shadow,
								 clock_ok, now_ns, ledger_full);
	pgb_eval_unpin(slot);
	return res;
}

bool
pgb_release(PgbRuleSlot *slot, uint64_t expected_gen)
{
	int  pin_rc;
	bool released;

	if (slot == NULL || (uint32_t) expected_gen == 0u)
		return false;

	/*
	 * Pin eval_state across 64-bit rule_gen validation and active_state CAS so
	 * the slot cannot be retired and reused (preventing 32-bit tag ABA).
	 */
	pin_rc = pgb_eval_pin(slot, expected_gen);
	if (pin_rc <= 0)
		return false;

	released = pgb_release_pinned(slot, expected_gen);
	pgb_eval_unpin(slot);
	return released;
}

bool
pgb_log_rate_allow(pgb_atomic_u64 *window_state,
				   uint64_t now_sec,
				   uint32_t max_per_sec)
{
	uint64_t sec48;
	uint32_t eff_max;
	uint64_t cur;
	uint64_t cur_sec;
	uint32_t cur_cnt;
	uint64_t next;

	if (window_state == NULL || max_per_sec == 0u)
		return false;

	sec48 = (now_sec > PGB_LOG_SEC_MAX) ? PGB_LOG_SEC_MAX : now_sec;
	eff_max = (max_per_sec > (uint32_t) PGB_LOG_COUNT_MASK)
				  ? (uint32_t) PGB_LOG_COUNT_MASK
				  : max_per_sec;

	cur = pgb_atomic_load_acquire_u64(window_state);
	for (;;)
	{
		cur_sec = cur >> PGB_LOG_SEC_SHIFT;
		cur_cnt = (uint32_t) (cur & PGB_LOG_COUNT_MASK);

		if (sec48 < cur_sec)
		{
			/* Never rewind window backward on a stale/delayed timestamp. */
			return false;
		}
		else if (sec48 > cur_sec)
		{
			next = (sec48 << PGB_LOG_SEC_SHIFT) | 1ULL;
		}
		else
		{
			if (cur_cnt >= eff_max)
				return false;
			next = (cur_sec << PGB_LOG_SEC_SHIFT) | (uint64_t) (cur_cnt + 1u);
		}

		if (pgb_atomic_cas_u64(window_state, &cur, next))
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
