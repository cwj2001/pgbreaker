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

DEMO_PROJECT="pgbreaker-demo-$(id -u)"
COMPOSE=(docker compose -p "$DEMO_PROJECT")
OLTP_SQL="SELECT amount FROM orders WHERE id = 1;"
OLTP_EXPECTED="1.25"
POISON_SQL="SELECT count(*), pg_sleep(1.5) FROM orders WHERE id > 0;"

HOST_LOCK_DIR="/tmp/pgbreaker-demo-lock-$(id -u)"
HOST_LOCK_FILE="${HOST_LOCK_DIR}/pgbreaker-demo.lock"
LOCK_HELD=0
CONTAINER_READY=0
RULE_ID=""

stop_storm_and_wait() {
    local joined=0

    "${COMPOSE[@]}" exec -T pg sh -s <<'SH' >/dev/null 2>&1 && joined=1 || joined=0
touch /tmp/stop_storm
if [ ! -f /tmp/storm.running ] && [ ! -f /tmp/storm.done ]; then
    exit 0
fi
i=0
while [ ! -f /tmp/storm.done ] && [ "$i" -lt 100 ]; do
    if [ -f /tmp/storm.running ]; then
        pid=$(cat /tmp/storm.running 2>/dev/null || true)
        if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; then
            # Supervisor exited prematurely without completing wait; caller must
            # terminate any surviving app_user sessions before disarming.
            exit 2
        fi
    fi
    sleep 0.1
    i=$((i + 1))
done
if [ -f /tmp/storm.done ]; then
    rm -f /tmp/storm.running /tmp/storm.done
    exit 0
fi
exit 2
SH

    if [ "$joined" -ne 1 ]; then
        # Supervisor died prematurely or timed out: force-terminate surviving
        # app_user sessions and clear stale markers before continuing.
        "${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q -c \
            "SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = 'demo' AND usename = 'app_user' AND pid <> pg_backend_pid();" \
            >/dev/null 2>&1 || true
        "${COMPOSE[@]}" exec -T pg rm -f /tmp/storm.running /tmp/storm.done >/dev/null 2>&1 || true
        return 1
    fi
    return 0
}

cleanup() {
    local rc=$?
    trap - EXIT

    # Never touch container state unless this invocation owns the project lock.
    if [ "${LOCK_HELD:-0}" -ne 1 ]; then
        exit "$rc"
    fi

    if [ "${CONTAINER_READY:-0}" -eq 1 ]; then
        stop_storm_and_wait || true
        if [ -n "${RULE_ID:-}" ]; then
            "${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q \
                -c "SELECT pgbreaker.remove_rule(rule_id => ${RULE_ID});" >/dev/null 2>&1 || true
        fi
    fi

    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Acquire an owner-lifetime kernel flock in a fixed mode-0700 user-owned dir
# BEFORE starting/rebuilding the container (no O_TRUNC, crash-released).
(
    umask 077
    mkdir -m 0700 "$HOST_LOCK_DIR" 2>/dev/null || true
)
if [ ! -d "$HOST_LOCK_DIR" ] || [ -L "$HOST_LOCK_DIR" ] || [ ! -O "$HOST_LOCK_DIR" ]; then
    echo "ERROR: Untrusted lock directory '${HOST_LOCK_DIR}'." >&2
    exit 1
fi
chmod 0700 "$HOST_LOCK_DIR"
if [ -e "$HOST_LOCK_FILE" ] && [ -L "$HOST_LOCK_FILE" ]; then
    echo "ERROR: Untrusted symlink lock file '${HOST_LOCK_FILE}'." >&2
    exit 1
fi
exec 9>>"$HOST_LOCK_FILE"
if command -v flock >/dev/null 2>&1; then
    if ! flock -n 9; then
        echo "ERROR: Another pgbreaker demo run is already active (${HOST_LOCK_FILE})." >&2
        exit 1
    fi
    LOCK_HELD=1
elif command -v python3 >/dev/null 2>&1; then
    if ! python3 -c '
import errno, fcntl, sys
try:
    fcntl.flock(9, fcntl.LOCK_EX | fcntl.LOCK_NB)
except OSError as exc:
    if exc.errno in (errno.EACCES, errno.EAGAIN):
        sys.exit(1)
    raise
' 9>&9; then
        echo "ERROR: Another pgbreaker demo run is already active (${HOST_LOCK_FILE})." >&2
        exit 1
    fi
    LOCK_HELD=1
else
    echo "ERROR: Neither 'flock' nor 'python3' is available for crash-safe demo locking." >&2
    exit 1
fi

# Runs 20 core OLTP probes inside the container, prints summary to stderr,
# and emits "ok|admit_refused|other_err|retries_used|avg_ms" on stdout.
run_oltp_probe() {
    local label="$1"
    local pause_sec="${2:-0}"
    local max_retries="${3:-0}"

    "${COMPOSE[@]}" exec -T pg env \
        OLTP_SQL="$OLTP_SQL" \
        OLTP_EXPECTED="$OLTP_EXPECTED" \
        LABEL="$label" \
        PAUSE_SEC="$pause_sec" \
        MAX_RETRIES="$max_retries" \
        sh -s <<'SH'
set -u
now_ms() {
    awk '{printf "%.0f\n", $1 * 1000}' /proc/uptime
}
ok=0
admit_refused=0
other_err=0
retries_used=0
total_ms=0
first_other_err=""
i=0
while [ "$i" -lt 20 ]; do
    t0=$(now_ms)
    attempt=0
    while :; do
        if out=$(PGPASSWORD=app_pass psql -h 127.0.0.1 -U app_user -d demo -tAq -v ON_ERROR_STOP=1 -c "$OLTP_SQL" 2>&1); then
            if [ "$out" = "$OLTP_EXPECTED" ]; then
                t1=$(now_ms)
                ok=$((ok + 1))
                total_ms=$((total_ms + t1 - t0))
            else
                other_err=$((other_err + 1))
                if [ -z "$first_other_err" ]; then
                    first_other_err="unexpected OLTP result: '${out}' (expected '${OLTP_EXPECTED}')"
                fi
            fi
            break
        fi
        case "$out" in
            *"remaining connection slots are reserved"*|*"too many clients"*)
                if [ "$attempt" -lt "$MAX_RETRIES" ]; then
                    attempt=$((attempt + 1))
                    retries_used=$((retries_used + 1))
                    sleep 0.05
                    continue
                fi
                admit_refused=$((admit_refused + 1))
                break
                ;;
            *)
                other_err=$((other_err + 1))
                if [ -z "$first_other_err" ]; then
                    first_other_err="$out"
                fi
                break
                ;;
        esac
    done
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
printf '  %s: %d/20 ok, %d slot-admission refused, %d admission retries, %d other errors, avg=%d ms\n' \
    "$LABEL" "$ok" "$admit_refused" "$retries_used" "$other_err" "$avg_ms" >&2
if [ -n "$first_other_err" ]; then
    printf '  Sample unexpected error: %s\n' "$first_other_err" >&2
fi
printf '%d|%d|%d|%d|%d\n' "$ok" "$admit_refused" "$other_err" "$retries_used" "$avg_ms"
SH
}

parse_probe_output() {
    local raw="$1"
    local v

    IFS='|' read -r P_OK P_ADMIT P_OTHER P_RETRIES P_AVG_MS <<<"$raw"
    for v in "${P_OK:-}" "${P_ADMIT:-}" "${P_OTHER:-}" "${P_RETRIES:-}" "${P_AVG_MS:-}"; do
        if ! [[ "$v" =~ ^[0-9]+$ ]]; then
            echo "ERROR: Malformed OLTP probe output: '${raw}'" >&2
            return 1
        fi
    done
}

echo "==> Starting PostgreSQL 16 + pgbreaker demo service (project ${DEMO_PROJECT})..."
"${COMPOSE[@]}" up -d --build --wait
CONTAINER_READY=1

# Ensure any leftover storm from a prior crashed run is fully stopped and clear rules.
stop_storm_and_wait || true
"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q -c "SELECT pgbreaker.clear_rules();" >/dev/null

echo
echo "=== Phase 1: Healthy Baseline (core OLTP, 10 app connection slots) ==="
BASE_OUT="$(run_oltp_probe "Core OLTP" "0" "0")"
parse_probe_output "$BASE_OUT"
if [ "$P_OK" -ne 20 ] || [ "$P_ADMIT" -ne 0 ] || [ "$P_OTHER" -ne 0 ]; then
    echo "ERROR: Baseline failed (ok=${P_OK}, admit_refused=${P_ADMIT}, other_err=${P_OTHER})." >&2
    exit 1
fi

echo
echo "=== Phase 2: Poison Query Storm (12 slow workers starving all 10 slots) ==="
"${COMPOSE[@]}" exec -T pg rm -f /tmp/stop_storm /tmp/storm.running /tmp/storm.done
"${COMPOSE[@]}" exec -Td pg env POISON_SQL="$POISON_SQL" sh -c '
uptime_sec() {
    awk "{printf \"%d\\n\", \$1}" /proc/uptime
}
echo "$$" > /tmp/storm.running
deadline=$(( $(uptime_sec) + 120 ))
w=0
while [ "$w" -lt 12 ]; do
    (
        while [ ! -f /tmp/stop_storm ] && [ "$(uptime_sec)" -lt "$deadline" ]; do
            if ! PGPASSWORD=app_pass psql -h 127.0.0.1 -U app_user -d demo -v ON_ERROR_STOP=1 -c "$POISON_SQL" >/dev/null 2>&1; then
                sleep 0.1
            fi
        done
    ) &
    w=$((w + 1))
done
wait
touch /tmp/storm.done
rm -f /tmp/storm.running
'

# Let the poison workers saturate all 10 non-superuser slots.
sleep 1
STORM_OUT="$(run_oltp_probe "Core OLTP during storm (unprotected)" "0.05" "0")"
parse_probe_output "$STORM_OUT"
if [ "$P_OTHER" -ne 0 ]; then
    echo "ERROR: Encountered ${P_OTHER} unexpected non-starvation errors during storm." >&2
    exit 1
fi
if [ "$P_ADMIT" -lt 1 ]; then
    echo "ERROR: Expected at least one confirmed slot-admission refusal during storm (got 0; ok=${P_OK}/20)." >&2
    exit 1
fi

echo
echo "=== Phase 3: Live Circuit Breaker via pgbreaker.trip() (superuser reserved slot) ==="
POISON_QID=""
poll_deadline=$((SECONDS + 5))
while [ "$SECONDS" -lt "$poll_deadline" ]; do
    POISON_QID="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c "
SELECT query_id
FROM pg_stat_activity
WHERE usename = 'app_user'
  AND state = 'active'
  AND query LIKE '%pg_sleep%'
  AND query_id IS NOT NULL
LIMIT 1;
")"
    if [ -n "$POISON_QID" ]; then
        break
    fi
    sleep 0.1
done

if [ -z "$POISON_QID" ]; then
    echo "ERROR: Could not locate active poison query_id in pg_stat_activity within 5s wall-clock deadline." >&2
    exit 1
fi

echo "  Detected poison query_id=${POISON_QID} in pg_stat_activity."
echo "  Running: SELECT pgbreaker.trip(query_id => ${POISON_QID});"
RULE_ID="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c "SELECT pgbreaker.trip(query_id => ${POISON_QID});")"
if ! [[ "$RULE_ID" =~ ^[0-9]+$ ]]; then
    echo "ERROR: Unexpected rule_id returned by pgbreaker.trip(): '${RULE_ID}'" >&2
    exit 1
fi
echo "  Circuit breaker armed (rule_id=${RULE_ID}). Waiting 1.6s for in-flight poison queries to finish..."
sleep 1.6

REJECTS_BEFORE="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c \
    "SELECT COALESCE(rejects_total, 0) FROM pgbreaker.rules WHERE rule_id = ${RULE_ID};")"
if ! [[ "$REJECTS_BEFORE" =~ ^[0-9]+$ ]]; then
    echo "ERROR: Could not read initial rejects_total: '${REJECTS_BEFORE}'" >&2
    exit 1
fi

echo "  Testing core OLTP while poison storm is STILL hammering the database:"
REC_OUT="$(run_oltp_probe "Core OLTP after trip()" "0" "5")"
parse_probe_output "$REC_OUT"
if [ "$P_OK" -ne 20 ] || [ "$P_ADMIT" -ne 0 ] || [ "$P_OTHER" -ne 0 ]; then
    echo "ERROR: Post-trip OLTP recovery failed (ok=${P_OK}, admit_refused=${P_ADMIT}, other_err=${P_OTHER})." >&2
    exit 1
fi

REJECTS_AFTER="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c \
    "SELECT COALESCE(rejects_total, 0) FROM pgbreaker.rules WHERE rule_id = ${RULE_ID};")"
if ! [[ "$REJECTS_AFTER" =~ ^[0-9]+$ ]] || [ "$REJECTS_AFTER" -le "$REJECTS_BEFORE" ]; then
    echo "ERROR: Expected rejects_total to increase during recovery probes (before=${REJECTS_BEFORE}, after=${REJECTS_AFTER})." >&2
    exit 1
fi
echo "  Storm rejections recorded during recovery probes: $((REJECTS_AFTER - REJECTS_BEFORE)) (total=${REJECTS_AFTER})"

# Stop and join background storm workers before issuing the standalone sample
# so 10-slot reconnect churn cannot contend with the standalone 53P01 probe.
if ! stop_storm_and_wait; then
    echo "ERROR: Storm supervisor did not exit cleanly." >&2
    exit 1
fi

echo
echo "  Sample fast-fail error returned to standalone poison query:"
SAMPLE_RC=0
SAMPLE_ERR="$("${COMPOSE[@]}" exec -T pg env PGPASSWORD=app_pass \
    psql -h 127.0.0.1 -U app_user -d demo -v VERBOSITY=verbose -v ON_ERROR_STOP=1 -c "$POISON_SQL" 2>&1)" || SAMPLE_RC=$?
printf '%s\n' "$SAMPLE_ERR" | sed 's/^/    /'
if [ "$SAMPLE_RC" -eq 0 ]; then
    echo "ERROR: Expected standalone poison query to fail with non-zero exit code." >&2
    exit 1
fi
case "$SAMPLE_ERR" in
    *53P01*) ;;
    *)
        echo "ERROR: Expected SQLSTATE 53P01 in poison query rejection output." >&2
        exit 1
        ;;
esac

echo
echo "=== Phase 4: Live Rejection Telemetry ==="
"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -c \
    "SELECT rule_id, query_id, max_concurrency, active_count, hits_total, rejects_total FROM pgbreaker.rules;"

FINAL_REJECTS="$("${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -tAq -c \
    "SELECT COALESCE(rejects_total, 0) FROM pgbreaker.rules WHERE rule_id = ${RULE_ID};")"
if ! [[ "$FINAL_REJECTS" =~ ^[0-9]+$ ]] || [ "$FINAL_REJECTS" -le "$REJECTS_AFTER" ]; then
    echo "ERROR: Expected final rejects_total > ${REJECTS_AFTER} for rule_id=${RULE_ID}, got '${FINAL_REJECTS}'." >&2
    exit 1
fi

"${COMPOSE[@]}" exec -T pg psql -U postgres -d demo -q \
    -c "SELECT pgbreaker.remove_rule(rule_id => ${RULE_ID});" >/dev/null
RULE_ID=""
echo "Done. Tear down with: docker compose -p ${DEMO_PROJECT} down -v"
