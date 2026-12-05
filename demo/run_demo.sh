#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# 30-second pgbreaker chaos demo:
#   1. Baseline core OLTP queries under a fixed 10-slot app connection cap.
#   2. Poison slow query storm starves all 10 app connections.
#   3. Live `SELECT pgbreaker.trip(query_id)` (zero restart) immediately
#      rejects poison queries with SQLSTATE 53P01 and restores core OLTP.
# ---------------------------------------------------------------------------

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

COMPOSE=(docker compose)
OLTP_SQL="SELECT amount FROM orders WHERE id = 1;"
POISON_SQL="SELECT count(*), pg_sleep(1.5) FROM orders WHERE id > 0;"

cleanup() {
    "${COMPOSE[@]}" exec -T pg touch /tmp/stop_storm >/dev/null 2>&1 || true
}
trap cleanup EXIT INT TERM

run_oltp_probe() {
    local label="$1"
    local pause_sec="${2:-0}"

    "${COMPOSE[@]}" exec -T pg env \
        OLTP_SQL="$OLTP_SQL" \
        LABEL="$label" \
        PAUSE_SEC="$pause_sec" \
        sh -s <<'SH'
set -u
now_ms() {
    awk '{printf "%.0f\n", $1 * 1000}' /proc/uptime
}
ok=0
fail=0
total_ms=0
i=0
while [ "$i" -lt 20 ]; do
    t0=$(now_ms)
    if PGPASSWORD=app_pass psql -h 127.0.0.1 -U app_user -d demo -tAq -c "$OLTP_SQL" >/dev/null 2>&1; then
        t1=$(now_ms)
        ok=$((ok + 1))
        total_ms=$((total_ms + t1 - t0))
    else
        fail=$((fail + 1))
    fi
    if [ "$PAUSE_SEC" != "0" ]; then
        sleep "$PAUSE_SEC"
    fi
    i=$((i + 1))
done
if [ "$ok" -gt 0 ]; then
    avg_ms=$((total_ms / ok))
else
    avg_ms=0
fi
printf '  %s: %d/20 succeeded, %d starved/failed, avg=%d ms\n' "$LABEL" "$ok" "$fail" "$avg_ms"
SH
}

echo "==> Starting PostgreSQL 16 + pgbreaker demo container..."
"${COMPOSE[@]}" up -d --build --wait

# Ensure clean slate if demo is re-run against an existing container.
"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q -c "SELECT pgbreaker.clear_rules();" >/dev/null

echo
echo "=== Phase 1: Healthy Baseline (core OLTP, 10 app connection slots) ==="
run_oltp_probe "Core OLTP" "0"

echo
echo "=== Phase 2: Poison Query Storm (12 slow workers starving all 10 slots) ==="
# Launch 12 continuous poison workers inside the container; stop on sentinel file.
"${COMPOSE[@]}" exec -T pg rm -f /tmp/stop_storm /tmp/storm_53p01.log
"${COMPOSE[@]}" exec -Td pg env POISON_SQL="$POISON_SQL" sh -c '
w=0
while [ "$w" -lt 12 ]; do
    (
        while [ ! -f /tmp/stop_storm ]; do
            out=$(PGPASSWORD=app_pass psql -h 127.0.0.1 -U app_user -d demo -v VERBOSITY=verbose -v ON_ERROR_STOP=1 -c "$POISON_SQL" 2>&1 || true)
            case "$out" in
                *53P01*|*pgbreaker*)
                    printf "%s\n" "$out" >> /tmp/storm_53p01.log
                    sleep 0.1
                    ;;
                *"too many clients"*)
                    sleep 0.1
                    ;;
            esac
        done
    ) &
    w=$((w + 1))
done
wait
'

# Let the poison workers saturate all 10 non-superuser slots.
sleep 1
run_oltp_probe "Core OLTP during storm (unprotected)" "0.05"

echo
echo "=== Phase 3: Emergency 1-Second Circuit Breaker (superuser reserved slot) ==="
POISON_QID="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c "
SELECT query_id
FROM pg_stat_activity
WHERE usename = 'app_user'
  AND state = 'active'
  AND query LIKE '%pg_sleep%'
  AND query_id IS NOT NULL
LIMIT 1;
")"

if [ -z "$POISON_QID" ]; then
    echo "ERROR: Could not locate active poison query_id in pg_stat_activity." >&2
    exit 1
fi

echo "  Detected poison query_id=${POISON_QID} in pg_stat_activity."
echo "  Running: SELECT pgbreaker.trip(query_id => ${POISON_QID});"
RULE_ID="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c "SELECT pgbreaker.trip(query_id => ${POISON_QID});")"
echo "  Circuit breaker armed (rule_id=${RULE_ID}). Waiting 1.6s for in-flight poison queries to finish..."
sleep 1.6

echo "  Testing core OLTP while poison storm is STILL hammering the database:"
run_oltp_probe "Core OLTP after trip()" "0"

echo
echo "  Sample fast-fail error returned to poison query:"
"${COMPOSE[@]}" exec -T pg env PGPASSWORD=app_pass \
    psql -h 127.0.0.1 -U app_user -d demo -v VERBOSITY=verbose -c "$POISON_SQL" 2>&1 | sed 's/^/    /' || true

# Stop background poison storm and wait briefly for connections to close cleanly.
"${COMPOSE[@]}" exec -T pg touch /tmp/stop_storm
sleep 0.5

echo
echo "=== Phase 4: Live Counters & Zero-Leak Verification ==="
"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -c \
    "SELECT rule_id, query_id, max_concurrency, active_count, hits_total, rejects_total FROM pgbreaker.rules;"

"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q -c "SELECT pgbreaker.clear_rules();" >/dev/null
echo "Done. Tear down with: docker compose down -v"
