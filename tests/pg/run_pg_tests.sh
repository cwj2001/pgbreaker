#!/usr/bin/env bash
#-------------------------------------------------------------------------
#
# tests/pg/run_pg_tests.sh
#    End-to-end PostgreSQL integration, zero-leak chaos, standby, and
#    pgbench micro-benchmark verification suite for pgbreaker.
#
# Usage:
#    PG_CONFIG=pg_config bash tests/pg/run_pg_tests.sh
#    SKIP_BENCH=1 bash tests/pg/run_pg_tests.sh
#
# Copyright (c) 2026, pgbreaker contributors
#
#-------------------------------------------------------------------------

set -euo pipefail

PG_CONFIG="${PG_CONFIG:-pg_config}"
SKIP_BENCH="${SKIP_BENCH:-0}"
BENCH_SECONDS="${BENCH_SECONDS:-5}"
BENCH_WARMUP="${BENCH_WARMUP:-2}"
BENCH_CLIENTS="${BENCH_CLIENTS:-8}"
BENCH_THREADS="${BENCH_THREADS:-4}"

if ! command -v "$PG_CONFIG" >/dev/null 2>&1; then
	echo "ERROR: pg_config not found ('$PG_CONFIG'). Install postgresql-server-devel or set PG_CONFIG." >&2
	exit 1
fi

PGBIN="$("$PG_CONFIG" --bindir)"
PKGLIBDIR="$("$PG_CONFIG" --pkglibdir)"
SHAREDIR="$("$PG_CONFIG" --sharedir)"
PG_VERSION="$("$PG_CONFIG" --version)"
PG_MAJOR="$(printf '%s' "$PG_VERSION" | sed -E 's/^PostgreSQL ([0-9]+).*/\1/')"

for bin in initdb pg_ctl psql pgbench; do
	if [ ! -x "$PGBIN/$bin" ]; then
		echo "ERROR: Required PostgreSQL binary '$PGBIN/$bin' not found." >&2
		exit 1
	fi
done

if [ ! -f "$PKGLIBDIR/pgbreaker.so" ] || [ ! -f "$SHAREDIR/extension/pgbreaker.control" ]; then
	echo "ERROR: pgbreaker extension is not installed in '$PKGLIBDIR' / '$SHAREDIR/extension'." >&2
	echo "Run 'make && sudo make install' first." >&2
	exit 1
fi

if [ "$(id -u)" -eq 0 ]; then
	echo "ERROR: run_pg_tests.sh must not run as root (initdb refuses root)." >&2
	exit 1
fi

# -------------------------------------------------------------------------
# Test Harness State & Cleanup Trap
# -------------------------------------------------------------------------

TMPDIR_ROOT="$(mktemp -d /tmp/pgbreaker-pgtest-XXXXXX)"
SOCK_DIR="$TMPDIR_ROOT/sock"
PRIMARY_DATA="$TMPDIR_ROOT/primary"
PRIMARY_LOG="$TMPDIR_ROOT/primary.log"
STANDBY_DATA="$TMPDIR_ROOT/standby"
STANDBY_LOG="$TMPDIR_ROOT/standby.log"
mkdir -p "$SOCK_DIR"

SUPERUSER="$(id -un)"
PASS_COUNT=0
ASSERT_COUNT=0

pick_free_port() {
	python3 -c '
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
'
}

PRIMARY_PORT="$(pick_free_port)"
STANDBY_PORT="$(pick_free_port)"
while [ "$STANDBY_PORT" = "$PRIMARY_PORT" ]; do
	STANDBY_PORT="$(pick_free_port)"
done

cleanup() {
	set +e
	if [ -f "$STANDBY_DATA/postmaster.pid" ]; then
		"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -m immediate stop >/dev/null 2>&1 || true
	fi
	if [ -f "$PRIMARY_DATA/postmaster.pid" ]; then
		"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -m immediate stop >/dev/null 2>&1 || true
	fi
	if [ "${KEEP_TMP:-0}" != "1" ]; then
		rm -rf "$TMPDIR_ROOT"
	else
		echo "Preserved temp directory: $TMPDIR_ROOT"
	fi
}
trap cleanup EXIT INT TERM

# -------------------------------------------------------------------------
# Assertion & Query Helpers
# -------------------------------------------------------------------------

fail() {
	echo "  [FAIL] $*" >&2
	if [ -f "$PRIMARY_LOG" ]; then
		echo "--- Last 30 lines of primary.log ---" >&2
		tail -n 30 "$PRIMARY_LOG" >&2 || true
	fi
	if [ -f "$STANDBY_LOG" ]; then
		echo "--- Last 20 lines of standby.log ---" >&2
		tail -n 20 "$STANDBY_LOG" >&2 || true
	fi
	exit 1
}

pass_suite() {
	PASS_COUNT=$((PASS_COUNT + 1))
	echo "  [PASS] $*"
}

assert_eq() {
	local actual="$1"
	local expected="$2"
	local msg="$3"
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	if [ "$actual" != "$expected" ]; then
		fail "$msg (expected='$expected', actual='$actual')"
	fi
}

assert_contains() {
	local haystack="$1"
	local needle="$2"
	local msg="$3"
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	case "$haystack" in
		*"$needle"*) ;;
		*) fail "$msg (expected substring '$needle' in '$haystack')" ;;
	esac
}

assert_ge() {
	local actual="$1"
	local min_val="$2"
	local msg="$3"
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	if [ "$actual" -lt "$min_val" ]; then
		fail "$msg (expected >= $min_val, actual=$actual)"
	fi
}

assert_le() {
	local actual="$1"
	local max_val="$2"
	local msg="$3"
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	if [ "$actual" -gt "$max_val" ]; then
		fail "$msg (expected <= $max_val, actual=$actual)"
	fi
}

psql_su() {
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

psql_su_db() {
	local db="$1"
	shift
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d "$db" -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

psql_user() {
	local user="$1"
	shift
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$user" -d postgres -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

psql_user_db() {
	local user="$1"
	local db="$2"
	shift 2
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$user" -d "$db" -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

psql_standby_su() {
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$STANDBY_PORT" -U "$SUPERUSER" -d postgres -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

psql_standby_user() {
	local user="$1"
	shift
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$STANDBY_PORT" -U "$user" -d postgres -X -q -t -A -v ON_ERROR_STOP=1 "$@"
}

# Run SQL with VERBOSITY=verbose and capture output + exit code.
run_sql_capture() {
	local _rsc_port="$1"
	local _rsc_user="$2"
	local _rsc_db="$3"
	local _rsc_sql="$4"
	local _rsc_out_var="$5"
	local _rsc_rc_var="$6"
	local _rsc_output=""
	local _rsc_rc=0

	set +e
	_rsc_output="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$_rsc_port" -U "$_rsc_user" -d "$_rsc_db" -X -v ON_ERROR_STOP=1 2>&1 <<EOF
\set VERBOSITY verbose
$_rsc_sql
EOF
)"
	_rsc_rc=$?
	set -e
	printf -v "$_rsc_out_var" '%s' "$_rsc_output"
	printf -v "$_rsc_rc_var" '%s' "$_rsc_rc"
}

get_query_id() {
	local sql="$1"
	local db="${2:-postgres}"
	local qid
	qid="$(psql_su_db "$db" -c "EXPLAIN (VERBOSE) $sql" | sed -nE 's/.*Query Identifier:[[:space:]]*(-?[0-9]+).*/\1/p' | head -n 1)"
	if [ -z "$qid" ]; then
		fail "Could not extract Query Identifier for SQL: $sql"
	fi
	printf '%s' "$qid"
}

wait_for_active_count() {
	local rule_id="$1"
	local expected="$2"
	local timeout_ms="${3:-5000}"
	local waited=0
	local cur=""

	while [ "$waited" -lt "$timeout_ms" ]; do
		cur="$(psql_su -c "SELECT COALESCE((SELECT active_count FROM pgbreaker.rules WHERE rule_id = $rule_id), -1)")"
		if [ "$cur" = "$expected" ]; then
			return 0
		fi
		sleep 0.05
		waited=$((waited + 50))
	done
	fail "Timed out waiting for rule_id=$rule_id active_count=$expected (last='$cur')"
}

now_ms() {
	python3 -c 'import time; print(int(time.time() * 1000))'
}

set_shared_preload() {
	local conf="$1"
	local val="$2"
	python3 - "$conf" "$val" <<'PY'
import re, sys
path, val = sys.argv[1], sys.argv[2]
txt = open(path, "r", encoding="utf-8").read()
txt = re.sub(r"^shared_preload_libraries\s*=.*$", f"shared_preload_libraries = '{val}'", txt, flags=re.M)
open(path, "w", encoding="utf-8").write(txt)
PY
}

assert_all_active_zero() {
	local context="$1"
	local total
	total="$(psql_su -c "SELECT COALESCE(SUM(active_count), 0) FROM pgbreaker.rules")"
	assert_eq "$total" "0" "$context: total active_count across all rules must be 0"
}

reload_conf_and_wait() {
	local setting="$1"
	local expected="$2"
	local waited=0
	local val=""

	psql_su -c "SELECT pg_reload_conf();" >/dev/null
	while [ "$waited" -lt 3000 ]; do
		val="$(psql_su -c "SHOW $setting;")"
		if [ "$val" = "$expected" ]; then
			return 0
		fi
		sleep 0.05
		waited=$((waited + 50))
	done
	fail "Timed out waiting for GUC $setting=$expected after reload (last='$val')"
}

# -------------------------------------------------------------------------
# Cluster Initialization
# -------------------------------------------------------------------------

echo "=== pgbreaker PostgreSQL Integration, Chaos & Benchmark Suite ==="
echo "PostgreSQL: $PG_VERSION (major=$PG_MAJOR, port=$PRIMARY_PORT)"

"$PGBIN/initdb" -D "$PRIMARY_DATA" -U "$SUPERUSER" --auth=trust --encoding=UTF8 --locale=C >/dev/null 2>&1

cat >> "$PRIMARY_DATA/postgresql.conf" <<EOF
listen_addresses = '127.0.0.1'
port = $PRIMARY_PORT
unix_socket_directories = '$SOCK_DIR'
max_connections = 64
shared_preload_libraries = 'pgbreaker'
compute_query_id = 'on'
wal_level = 'replica'
max_wal_senders = 4
hot_standby = on
logging_collector = off
log_min_messages = warning
EOF

cat >> "$PRIMARY_DATA/pg_hba.conf" <<EOF
host replication $SUPERUSER 127.0.0.1/32 trust
EOF

"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

# Prepare test roles, databases, and tables.
psql_su <<'SQL'
CREATE ROLE app_user LOGIN NOSUPERUSER;
CREATE ROLE app_user2 LOGIN NOSUPERUSER;
CREATE ROLE reserved_user LOGIN NOSUPERUSER;
CREATE ROLE dyn_user LOGIN NOSUPERUSER;
CREATE DATABASE appdb;
CREATE TABLE pgb_test_tbl (id int PRIMARY KEY, val text);
INSERT INTO pgb_test_tbl SELECT g, 'row-' || g FROM generate_series(1, 20000) AS g;
ANALYZE pgb_test_tbl;
GRANT SELECT ON pgb_test_tbl TO PUBLIC;
SQL

if [ "$PG_MAJOR" -ge 16 ]; then
	psql_su -c "GRANT pg_use_reserved_connections TO reserved_user;" >/dev/null
fi

# -------------------------------------------------------------------------
# Test 1: Basic API & Views
# -------------------------------------------------------------------------
test_01_basic_api() {
	local out rc r1 r2 r3 removed cleared status_row
	local q1 q2

	# CREATE EXTENSION pgbreaker should work cleanly (auto-creating schema pgbreaker).
	psql_su -c "CREATE EXTENSION pgbreaker;" >/dev/null

	# Verify initial status view.
	status_row="$(psql_su -c "SELECT enabled, shadow, log_rejects, rule_count, max_rules, persist_path FROM pgbreaker.status;")"
	assert_contains "$status_row" "t|f|f|0|1024|" "initial status view values"
	assert_contains "$status_row" "/pg_stat/pgbreaker.rules" "status view persist_path"

	q1="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 1")"
	q2="$(get_query_id "SELECT count(*) FROM pgb_test_tbl WHERE id < 100")"

	# trip()
	r1="$(psql_su -c "SELECT pgbreaker.trip(query_id => $q1);")"
	assert_eq "$r1" "1" "trip() first rule_id"

	out="$(psql_su -c "SELECT rule_id, query_id, db_oid, db_name, role_oid, role_name, max_concurrency, max_qps, burst, shadow, active_count FROM pgbreaker.rules WHERE rule_id = $r1;")"
	assert_eq "$out" "1|$q1|0||0||0|-1|0|f|0" "trip() rule row layout"

	# set_rule() upsert on same key preserves rule_id and updates limits.
	r1_up="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => 5, max_qps => 50, burst => 10, shadow => true);")"
	assert_eq "$r1_up" "$r1" "set_rule() upsert preserves rule_id"
	out="$(psql_su -c "SELECT max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules WHERE rule_id = $r1;")"
	assert_eq "$out" "5|50|10|t" "set_rule() upsert updated fields"

	# set_rule() with db_name and role_name resolves OIDs and names.
	r2="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $q2, db_name => 'postgres', role_name => 'app_user', max_concurrency => 3);")"
	assert_eq "$r2" "2" "second rule_id"
	out="$(psql_su -c "SELECT db_name, role_name, max_concurrency, max_qps FROM pgbreaker.rules WHERE rule_id = $r2;")"
	assert_eq "$out" "postgres|app_user|3|-1" "db_name and role_name resolved in rules view"

	# Verify status rule_count == 2.
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "2" "status rule_count=2"

	# trip(0) must be rejected to prevent accidental instance-wide blackout.
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT pgbreaker.trip(0);" out rc
	assert_eq "$rc" "3" "trip(0) is rejected"
	assert_contains "$out" "22023" "trip(0) raises SQLSTATE 22023"

	# Parameter validation errors.
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => -2);" out rc
	assert_eq "$rc" "3" "max_concurrency=-2 fails"
	assert_contains "$out" "22023" "max_concurrency=-2 SQLSTATE 22023"

	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT pgbreaker.set_rule(query_id => $q1, max_qps => 0);" out rc
	assert_eq "$rc" "3" "max_qps=0 fails"
	assert_contains "$out" "22023" "max_qps=0 SQLSTATE 22023"

	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT pgbreaker.set_rule(query_id => $q1, burst => -1);" out rc
	assert_eq "$rc" "3" "burst=-1 fails"
	assert_contains "$out" "22023" "burst=-1 SQLSTATE 22023"

	# Dropped role_oid must render NULL role_name in pgbreaker.rules without crashing.
	psql_su -c "CREATE ROLE pgb_temp_drop_role LOGIN NOSUPERUSER;" >/dev/null
	local drop_rid
	drop_rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $q1, role_name => 'pgb_temp_drop_role', max_concurrency => 2);")"
	psql_su -c "DROP ROLE pgb_temp_drop_role;" >/dev/null
	out="$(psql_su -c "SELECT role_oid > 0, role_name IS NULL FROM pgbreaker.rules WHERE rule_id = $drop_rid;")"
	assert_eq "$out" "t|t" "dropped role renders NULL role_name safely in pgbreaker.rules"
	psql_su -c "SELECT pgbreaker.remove_rule($drop_rid);" >/dev/null

	# remove_rule()
	removed="$(psql_su -c "SELECT pgbreaker.remove_rule(rule_id => $r2);")"
	assert_eq "$removed" "t" "remove_rule() returns true for existing rule"
	removed="$(psql_su -c "SELECT pgbreaker.remove_rule(rule_id => $r2);")"
	assert_eq "$removed" "f" "remove_rule() returns false on second call"

	# clear_rules()
	r3="$(psql_su -c "SELECT pgbreaker.trip($q2);")"
	assert_eq "$r3" "4" "rule_id monotonic after dropped-role rule"
	cleared="$(psql_su -c "SELECT pgbreaker.clear_rules();")"
	assert_eq "$cleared" "2" "clear_rules() returns exact cleared count"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "rule_count=0 after clear_rules()"

	# reset_stats() clears cumulative counters ONLY and preserves active_count!
	local sleep_qid sleep_rid bg_pid stats_before stats_after
	sleep_qid="$(get_query_id "SELECT pg_sleep(1.0)")"
	sleep_rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $sleep_qid, max_concurrency => 2);")"

	# Accumulate hits + rejects first.
	psql_user app_user -c "SELECT pg_sleep(0.05);" >/dev/null
	psql_user app_user -c "SELECT pg_sleep(1.2);" >/dev/null &
	bg_pid=$!
	wait_for_active_count "$sleep_rid" "1" 4000

	stats_before="$(psql_su -c "SELECT active_count, hits_total FROM pgbreaker.rules WHERE rule_id = $sleep_rid;")"
	assert_eq "$stats_before" "1|2" "before reset_stats(): active_count=1, hits_total=2"

	psql_su -c "SELECT pgbreaker.reset_stats();" >/dev/null
	stats_after="$(psql_su -c "SELECT active_count, hits_total, rejects_total, shadows_total FROM pgbreaker.rules WHERE rule_id = $sleep_rid;")"
	assert_eq "$stats_after" "1|0|0|0" "after reset_stats(): active_count preserved (=1), cumulative stats zeroed"

	wait "$bg_pid"
	assert_all_active_zero "after reset_stats() sleeping query finishes"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	pass_suite "Test 1: Basic API (CREATE EXTENSION, trip, set_rule upsert, remove_rule, clear_rules, reset_stats, views)"
}

# -------------------------------------------------------------------------
# Test 2: Enforcement vs Shadow Mode & Rate-Limited Reject Logs
# -------------------------------------------------------------------------
test_02_shadow_and_enforce() {
	local qid rid out rc row log_before log_after log_hits i

	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 7")"

	# 2a. Per-rule shadow=true with max_concurrency=0 (would trip if enforced).
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 0, shadow => true);")"
	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 7;")"
	assert_eq "$out" "row-7" "per-rule shadow=true allows query"
	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total, shadows_total FROM pgbreaker.rules WHERE rule_id = $rid;")"
	assert_eq "$row" "0|1|0|1" "per-rule shadow counters (active=0, hits=1, rejects=0, shadows=1)"

	# 2b. Switch rule to enforce (shadow=false).
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 0, shadow => false);" >/dev/null
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 7;" out rc
	assert_eq "$rc" "3" "enforced tripped rule rejects non-superuser"
	assert_contains "$out" "53P01" "rejection uses SQLSTATE 53P01"
	assert_contains "$out" "pgbreaker: query rejected by circuit breaker" "rejection errmsg"
	assert_contains "$out" "pgbreaker rule_id=$rid reason=concurrency_limit query_id=$qid" "rejection errdetail"
	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total, shadows_total FROM pgbreaker.rules WHERE rule_id = $rid;")"
	assert_eq "$row" "0|2|1|1" "enforce rejection incremented hits & rejects"

	# 2c. Global pgbreaker.shadow=on via SIGHUP overrides rule shadow=false.
	psql_su -c "ALTER SYSTEM SET pgbreaker.shadow = on;" >/dev/null
	reload_conf_and_wait "pgbreaker.shadow" "on"
	assert_eq "$(psql_su -c "SELECT shadow FROM pgbreaker.status;")" "t" "status.shadow=t after SIGHUP"

	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 7;")"
	assert_eq "$out" "row-7" "global pgbreaker.shadow=on allows tripped query"
	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total, shadows_total FROM pgbreaker.rules WHERE rule_id = $rid;")"
	assert_eq "$row" "0|3|1|2" "global shadow incremented shadows_total without incrementing rejects_total"

	# Restore pgbreaker.shadow=off.
	psql_su -c "ALTER SYSTEM SET pgbreaker.shadow = off;" >/dev/null
	reload_conf_and_wait "pgbreaker.shadow" "off"

	# 2d. Rate-limited rejection logging (pgbreaker.log_rejects = on via SIGHUP).
	psql_su -c "ALTER SYSTEM SET pgbreaker.log_rejects = on;" >/dev/null
	reload_conf_and_wait "pgbreaker.log_rejects" "on"
	log_before="$(wc -l < "$PRIMARY_LOG")"

	# Trigger 30 rapid rejections in a single psql session (well within 1 second).
	{
		for i in $(seq 1 30); do
			echo "SELECT val FROM pgb_test_tbl WHERE id = 7;"
		done
	} | "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -q >/dev/null 2>&1 || true

	log_after="$(wc -l < "$PRIMARY_LOG")"
	log_hits="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG" | grep -c "pgbreaker: rejected query" || true)"
	assert_ge "$log_hits" "1" "pgbreaker.log_rejects=on emitted reject log lines"
	assert_le "$log_hits" "20" "pgbreaker.log_rejects rate-limited 30 rapid rejections to <=20 lines (<=10/sec)"

	psql_su -c "ALTER SYSTEM SET pgbreaker.log_rejects = off;" >/dev/null
	reload_conf_and_wait "pgbreaker.log_rejects" "off"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	pass_suite "Test 2: Enforcement vs Shadow Mode (per-rule & global SIGHUP) + rate-limited reject logging (logged=$log_hits/30)"
}

# -------------------------------------------------------------------------
# Test 3: SIGHUP Emergency Bypass (pgbreaker.enabled = off)
# -------------------------------------------------------------------------
test_03_sighup_bypass() {
	local qid out rc

	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 11")"
	psql_su -c "SELECT pgbreaker.trip($qid);" >/dev/null

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 11;" out rc
	assert_eq "$rc" "3" "query blocked before emergency bypass"
	assert_contains "$out" "53P01" "blocked with 53P01"

	psql_su -c "ALTER SYSTEM SET pgbreaker.enabled = off;" >/dev/null
	reload_conf_and_wait "pgbreaker.enabled" "off"
	assert_eq "$(psql_su -c "SELECT enabled FROM pgbreaker.status;")" "f" "status.enabled=f"

	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 11;")"
	assert_eq "$out" "row-11" "SIGHUP pgbreaker.enabled=off immediately bypasses tripped rule"

	psql_su -c "ALTER SYSTEM SET pgbreaker.enabled = on;" >/dev/null
	reload_conf_and_wait "pgbreaker.enabled" "on"
	assert_eq "$(psql_su -c "SELECT enabled FROM pgbreaker.status;")" "t" "status.enabled=t restored"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 11;" out rc
	assert_eq "$rc" "3" "query blocked again after re-enabling"
	assert_contains "$out" "53P01" "re-enabled block uses 53P01"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 3: SIGHUP emergency bypass (pgbreaker.enabled = off / on)"
}

# -------------------------------------------------------------------------
# Test 4: Authorization, Safety Exemptions & Rule Precedence
# -------------------------------------------------------------------------
test_04_exemptions_auth_precedence() {
	local out rc qid fn

	# 4a. Catch-all trip (0, 0, 0) blocks app_user, NEVER blocks superuser or pg_use_reserved_connections.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, max_concurrency => 0);" >/dev/null

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
	assert_eq "$rc" "3" "non-superuser blocked by catch-all trip"
	assert_contains "$out" "53P01" "catch-all block SQLSTATE 53P01"

	out="$(psql_su -c "SELECT val FROM pgb_test_tbl WHERE id = 1;")"
	assert_eq "$out" "row-1" "superuser is hard-exempt from catch-all trip"

	if [ "$PG_MAJOR" -ge 16 ]; then
		out="$(psql_user reserved_user -c "SELECT val FROM pgb_test_tbl WHERE id = 1;")"
		assert_eq "$out" "row-1" "pg_use_reserved_connections member is exempt (PG 16+)"

		# Live syscache invalidation test on a single persistent dyn_user session!
		out="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U dyn_user -d postgres -X -t -A 2>&1 <<EOF
SELECT 'before_grant=' || val FROM pgb_test_tbl WHERE id = 1;
\! "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -c "GRANT pg_use_reserved_connections TO dyn_user;"
SELECT 'after_grant=' || val FROM pgb_test_tbl WHERE id = 1;
\! "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -c "REVOKE pg_use_reserved_connections FROM dyn_user;"
SELECT 'after_revoke=' || val FROM pgb_test_tbl WHERE id = 1;
EOF
)"
		assert_contains "$out" "after_grant=row-1" "dynamic GRANT pg_use_reserved_connections invalidates exemption cache live"
		# Before grant and after revoke must both have produced circuit breaker rejections.
		local reject_cnt
		reject_cnt="$(printf '%s\n' "$out" | grep -c "pgbreaker: query rejected by circuit breaker" || true)"
		assert_eq "$reject_cnt" "2" "dyn_user rejected before GRANT and again after REVOKE on same session"
	fi

	# 4b. EXPLAIN-only is exempt; EXPLAIN ANALYZE is enforced.
	out="$(psql_user app_user -c "EXPLAIN SELECT val FROM pgb_test_tbl WHERE id = 1;")"
	assert_contains "$out" "pgb_test_tbl" "EXPLAIN-only exempt for non-superuser"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "EXPLAIN ANALYZE SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
	assert_eq "$rc" "3" "EXPLAIN ANALYZE is enforced (cannot bypass breaker)"
	assert_contains "$out" "53P01" "EXPLAIN ANALYZE rejection uses 53P01"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# 4c. Parallel worker exemption (IsParallelWorker()): max_concurrency=1 allows a parallel query.
	local parallel_guc="debug_parallel_query"
	if [ "$PG_MAJOR" -lt 16 ]; then
		parallel_guc="force_parallel_mode"
	fi
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 1);" >/dev/null
	out="$(psql_user app_user <<SQL
SET $parallel_guc = on;
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SELECT count(*) FROM pgb_test_tbl WHERE length(val) > 0;
SQL
)"
	assert_eq "$out" "20000" "parallel query succeeds under max_concurrency=1 (workers exempt)"
	assert_all_active_zero "after parallel query"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# 4d. Non-superuser blocked from all 5 mutating APIs (SQL REVOKE + C superuser() check).
	for fn in \
		"SELECT pgbreaker.trip(12345);" \
		"SELECT pgbreaker.set_rule(query_id => 12345, max_concurrency => 1);" \
		"SELECT pgbreaker.remove_rule(1);" \
		"SELECT pgbreaker.clear_rules();" \
		"SELECT pgbreaker.reset_stats();"
	do
		run_sql_capture "$PRIMARY_PORT" app_user postgres "$fn" out rc
		assert_eq "$rc" "3" "non-superuser blocked from: $fn"
		assert_contains "$out" "42501" "insufficient_privilege SQLSTATE 42501 for: $fn"
	done

	# Even if EXECUTE is explicitly granted on trip(), C-level superuser() check STILL rejects!
	psql_su -c "GRANT EXECUTE ON FUNCTION pgbreaker.trip(bigint) TO app_user;" >/dev/null
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT pgbreaker.trip(12345);" out rc
	assert_eq "$rc" "3" "C-level superuser() check blocks trip() even after GRANT EXECUTE"
	assert_contains "$out" "must be superuser to call pgbreaker.trip()" "C-level superuser() error message"
	psql_su -c "REVOKE EXECUTE ON FUNCTION pgbreaker.trip(bigint) FROM app_user;" >/dev/null

	# Non-superuser CAN query read-only views.
	out="$(psql_user app_user -c "SELECT enabled FROM pgbreaker.status;")"
	assert_eq "$out" "t" "non-superuser can read pgbreaker.status"
	out="$(psql_user app_user -c "SELECT count(*) FROM pgbreaker.rules;")"
	assert_eq "$out" "0" "non-superuser can read pgbreaker.rules"

	# 4e. Rule specificity precedence: (q, d, r) beats (q, 0, 0).
	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 20")"
	psql_su -c "SELECT pgbreaker.trip($qid);" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, db_name => 'postgres', role_name => 'app_user', max_concurrency => 5);" >/dev/null

	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 20;")"
	assert_eq "$out" "row-20" "more-specific (q, d, r) allow rule overrides (q, 0, 0) trip"

	run_sql_capture "$PRIMARY_PORT" app_user2 postgres "SELECT val FROM pgb_test_tbl WHERE id = 20;" out rc
	assert_eq "$rc" "3" "app_user2 still hits (q, 0, 0) trip rule"
	assert_contains "$out" "53P01" "app_user2 rejected with 53P01"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 4: Non-superuser enforcement, superuser/reserved/EXPLAIN/parallel exemptions, C-level auth & precedence"
}

# -------------------------------------------------------------------------
# Test 5: Concurrency Limit (max_concurrency = 2) with Parallel Sessions
# -------------------------------------------------------------------------
test_05_concurrency_limit() {
	local qid rid pid1 pid2 out rc t0 t1 elapsed_ms row

	qid="$(get_query_id "SELECT pg_sleep(1.5)")"
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 2);")"

	psql_user app_user -c "SELECT pg_sleep(1.5);" >/dev/null &
	pid1=$!
	psql_user app_user -c "SELECT pg_sleep(1.5);" >/dev/null &
	pid2=$!

	wait_for_active_count "$rid" "2" 4000

	# 3rd concurrent session must fail immediately (fast-fail, no waiting).
	t0="$(now_ms)"
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT pg_sleep(1.5);" out rc
	t1="$(now_ms)"
	elapsed_ms=$((t1 - t0))

	assert_eq "$rc" "3" "3rd concurrent session rejected"
	assert_contains "$out" "53P01" "3rd session SQLSTATE 53P01"
	assert_contains "$out" "pgbreaker rule_id=$rid reason=concurrency_limit" "3rd session DETAIL"
	assert_le "$elapsed_ms" "800" "3rd session fast-failed immediately (<800ms, actual=${elapsed_ms}ms)"

	wait "$pid1" || fail "1st concurrent session exited non-zero"
	wait "$pid2" || fail "2nd concurrent session exited non-zero"

	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total FROM pgbreaker.rules WHERE rule_id = $rid;")"
	assert_eq "$row" "0|3|1" "post-completion concurrency stats (active=0, hits=3, rejects=1)"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 5: Concurrency limit (max_concurrency=2, 3rd fast-failed in ${elapsed_ms}ms, active_count=0)"
}

# -------------------------------------------------------------------------
# Test 6: Zero-Leak Chaos Tests
# -------------------------------------------------------------------------
test_06_zero_leak_chaos() {
	local rid out rc bg_pid target_pid i

	# Create a recursive PL/pgSQL function that also catches an internal exception.
	psql_su <<'SQL'
CREATE OR REPLACE FUNCTION public.pgb_chaos_recurse(depth int)
RETURNS int
LANGUAGE plpgsql
AS $$
DECLARE
	cnt int;
BEGIN
	SELECT count(*) INTO cnt FROM pgb_test_tbl WHERE id <= depth;
	BEGIN
		PERFORM 1 / 0;
	EXCEPTION WHEN division_by_zero THEN
		cnt := cnt + 1;
	END;
	IF depth > 1 THEN
		RETURN cnt + public.pgb_chaos_recurse(depth - 1);
	END IF;
	RETURN cnt;
END;
$$;
GRANT EXECUTE ON FUNCTION public.pgb_chaos_recurse(int) TO PUBLIC;
SQL

	# Role-scoped concurrency rule covering ALL app_user queries.
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 2);")"

	# 6a. Forced runtime ERROR (divide by zero) repeated 5 times.
	for i in 1 2 3 4 5; do
		run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT 1 / (g - g) FROM generate_series(1, 3) AS g;" out rc
		assert_eq "$rc" "3" "divide-by-zero run $i errored"
		assert_contains "$out" "22012" "divide-by-zero SQLSTATE 22012"
	done
	assert_all_active_zero "chaos 6a (divide-by-zero ERROR)"

	# 6b. statement_timeout abort.
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SET statement_timeout = '150ms'; SELECT pg_sleep(5);" out rc
	assert_eq "$rc" "3" "statement_timeout errored"
	assert_contains "$out" "57014" "statement_timeout SQLSTATE 57014"
	assert_all_active_zero "chaos 6b (statement_timeout)"

	# 6c. pg_cancel_backend() mid-execution.
	local cancel_out="$TMPDIR_ROOT/cancel.out"
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -v ON_ERROR_STOP=1 \
		-c "SET application_name = 'pgb_cancel_target'; SELECT pg_sleep(10);" >"$cancel_out" 2>&1 &
	bg_pid=$!
	wait_for_active_count "$rid" "1" 4000
	target_pid="$(psql_su -c "SELECT pid FROM pg_stat_activity WHERE application_name = 'pgb_cancel_target' AND usename = 'app_user' LIMIT 1;")"
	if [ -z "$target_pid" ]; then
		fail "chaos 6c: could not find backend pid to cancel"
	fi
	psql_su -c "SELECT pg_cancel_backend($target_pid);" >/dev/null
	set +e
	wait "$bg_pid"
	rc=$?
	set -e
	if [ "$rc" -eq 0 ]; then
		fail "chaos 6c: canceled session unexpectedly exited 0"
	fi
	assert_contains "$(cat "$cancel_out")" "canceling statement due to user request" "chaos 6c cancel error message"
	assert_all_active_zero "chaos 6c (pg_cancel_backend)"

	# 6d. pg_terminate_backend() mid-execution (exercises before_shmem_exit).
	local term_out="$TMPDIR_ROOT/term.out"
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -v ON_ERROR_STOP=1 \
		-c "SET application_name = 'pgb_term_target'; SELECT pg_sleep(10);" >"$term_out" 2>&1 &
	bg_pid=$!
	wait_for_active_count "$rid" "1" 4000
	target_pid="$(psql_su -c "SELECT pid FROM pg_stat_activity WHERE application_name = 'pgb_term_target' AND usename = 'app_user' LIMIT 1;")"
	if [ -z "$target_pid" ]; then
		fail "chaos 6d: could not find backend pid to terminate"
	fi
	psql_su -c "SELECT pg_terminate_backend($target_pid);" >/dev/null
	set +e
	wait "$bg_pid"
	rc=$?
	set -e
	if [ "$rc" -eq 0 ]; then
		fail "chaos 6d: terminated session unexpectedly exited 0"
	fi
	# Give backend a brief moment to complete shmem exit cleanup if still tearing down.
	wait_for_active_count "$rid" "0" 3000
	assert_all_active_zero "chaos 6d (pg_terminate_backend)"

	# 6e. SAVEPOINT + ERROR + ROLLBACK TO SAVEPOINT + cursor abort + cursor reparent (RELEASE SAVEPOINT).
	"$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -q >/dev/null 2>&1 <<'SQL'
BEGIN;
SAVEPOINT sp1;
SELECT 1 / 0;
ROLLBACK TO SAVEPOINT sp1;
SAVEPOINT sp2;
DECLARE c_abort CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;
FETCH 1 FROM c_abort;
ROLLBACK TO SAVEPOINT sp2;
SAVEPOINT sp3;
DECLARE c_keep CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;
FETCH 1 FROM c_keep;
RELEASE SAVEPOINT sp3;
FETCH 1 FROM c_keep;
COMMIT;

BEGIN;
SAVEPOINT sp_outer;
DECLARE c_outer CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;
FETCH 1 FROM c_outer;
ROLLBACK;

BEGIN;
DECLARE c_first CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;
DECLARE c_second CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;
FETCH 1 FROM c_first;
FETCH 1 FROM c_second;
CLOSE c_first;
CLOSE c_second;
COMMIT;
SQL
	assert_all_active_zero "chaos 6e (SAVEPOINT / ROLLBACK TO SAVEPOINT / out-of-order cursors)"

	# 6f. PL/pgSQL deep recursion + internal EXCEPTION under max_concurrency=1 (no self-lock!).
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 1);" >/dev/null
	out="$(psql_user app_user -c "SELECT public.pgb_chaos_recurse(6);")"
	# sum_{d=1..6} (d + 1) = 2+3+4+5+6+7 = 27
	assert_eq "$out" "27" "PL/pgSQL nested recursion (depth 6) + EXCEPTION succeeded under max_concurrency=1"
	assert_all_active_zero "chaos 6f (PL/pgSQL nested recursion)"

	# 6g. Rule mutation / removal while query is in flight -> zero uint32 underflow.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 2);" >/dev/null
	psql_user app_user -c "SELECT pg_sleep(0.8);" >/dev/null &
	bg_pid=$!
	wait_for_active_count "$rid" "1" 4000
	# Upsert rule (bumps rule_gen) while sleep is holding old rule_gen.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 4);" >/dev/null
	wait "$bg_pid"
	assert_all_active_zero "chaos 6g (in-flight rule_gen bump, no underflow)"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 6: Zero-leak chaos (ERROR, timeout, cancel, terminate, SAVEPOINT/cursors, PL/pgSQL recursion, mid-flight gen bump)"
}

# -------------------------------------------------------------------------
# Test 7: Extended Query Protocol & PREPARE / EXECUTE (Cached Generic Plans)
# -------------------------------------------------------------------------
test_07_extended_query_and_prepare() {
	local qid out rc

	# Extract the exact Param-based query_id used by PREPARE/EXECUTE & Extended Query Protocol.
	qid="$(psql_su <<'SQL' | sed -nE 's/.*Query Identifier:[[:space:]]*(-?[0-9]+).*/\1/p' | head -n 1
PREPARE pgb_qid_probe(int) AS SELECT count(*) FROM pgb_test_tbl WHERE id = $1;
EXPLAIN (VERBOSE) EXECUTE pgb_qid_probe(1);
SQL
)"
	if [ -z "$qid" ]; then
		fail "Test 7: could not extract Param-based Query Identifier"
	fi

	# 7a. PREPARE + EXECUTE with forced generic plan: warm up 6x, trip mid-session, assert 7th rejected!
	set +e
	out="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -v ON_ERROR_STOP=1 2>&1 <<EOF
\set VERBOSITY verbose
SET plan_cache_mode = force_generic_plan;
PREPARE pgb_cached_q(int) AS SELECT count(*) FROM pgb_test_tbl WHERE id = \$1;
EXECUTE pgb_cached_q(1);
EXECUTE pgb_cached_q(2);
EXECUTE pgb_cached_q(3);
EXECUTE pgb_cached_q(4);
EXECUTE pgb_cached_q(5);
EXECUTE pgb_cached_q(6);
\! "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -c "SELECT pgbreaker.trip($qid);"
EXECUTE pgb_cached_q(7);
EOF
)"
	rc=$?
	set -e
	assert_eq "$rc" "3" "cached PREPARE/EXECUTE rejected after mid-session trip()"
	assert_contains "$out" "53P01" "PREPARE/EXECUTE rejection SQLSTATE 53P01"
	assert_contains "$out" "query_id=$qid" "PREPARE/EXECUTE matched exact query_id"

	# 7b. Wire-level Extended Query Protocol via psql \bind (PG 16+).
	if [ "$PG_MAJOR" -ge 16 ]; then
		set +e
		out="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -v ON_ERROR_STOP=1 2>&1 <<'EOF'
\set VERBOSITY verbose
SELECT count(*) FROM pgb_test_tbl WHERE id = $1 \bind 42 \g
EOF
)"
		rc=$?
		set -e
		assert_eq "$rc" "3" "wire Extended Query Protocol (\\bind) rejected"
		assert_contains "$out" "53P01" "Extended Query Protocol rejection SQLSTATE 53P01"
	fi

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 7: Extended Query Protocol & PREPARE/EXECUTE cached generic plan interception"
}

# -------------------------------------------------------------------------
# Test 8: GCRA QPS Rate Limit (Burst + Rate Cap + Concurrency Rollback)
# -------------------------------------------------------------------------
test_08_gcra_qps() {
	local qid rid out ok_cnt rej_cnt i

	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 3")"
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => -1, max_qps => 5, burst => 3);")"

	# Send 12 rapid queries back-to-back inside a single session.
	out="$({
		echo '\set VERBOSITY verbose'
		for i in $(seq 1 12); do
			echo "SELECT val FROM pgb_test_tbl WHERE id = 3;"
		done
	} | "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -t -A 2>&1)"

	ok_cnt="$(printf '%s\n' "$out" | grep -c '^row-3$' || true)"
	rej_cnt="$(printf '%s\n' "$out" | grep -c 'reason=qps_limit' || true)"

	assert_ge "$ok_cnt" "3" "GCRA allowed at least initial burst (burst=3, ok=$ok_cnt)"
	assert_le "$ok_cnt" "5" "GCRA capped rapid 12-query flood (ok=$ok_cnt)"
	assert_ge "$rej_cnt" "7" "GCRA rejected excess queries with reason=qps_limit (rej=$rej_cnt)"
	assert_contains "$out" "53P01" "GCRA rejection uses SQLSTATE 53P01"

	# Wait 0.7s (~3.5 tokens replenished at 5 QPS) and verify recovery.
	sleep 0.7
	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 3;")"
	assert_eq "$out" "row-3" "GCRA allows queries again after token replenishment"

	# Combined concurrency + QPS: QPS rejection must roll back concurrency slot cleanly.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 2, max_qps => 5, burst => 2);" >/dev/null
	{
		for i in $(seq 1 8); do
			echo "SELECT val FROM pgb_test_tbl WHERE id = 3;"
		done
	} | "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -q >/dev/null 2>&1 || true

	assert_all_active_zero "GCRA combined concurrency+QPS rollback"
	assert_ge "$(psql_su -c "SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = $rid;")" "4" "combined rule recorded QPS rejections"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 8: GCRA QPS rate limit (burst=3/5QPS: ok=$ok_cnt, rejected=$rej_cnt, replenished OK, active_count=0)"
}

# -------------------------------------------------------------------------
# Test 9: Restart Persistence & Corrupt-File Fail-Open
# -------------------------------------------------------------------------
test_09_persistence_and_fail_open() {
	local q1 q2 q3 before_rules after_rules persist_file log_before new_logs out rc

	q1="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 101")"
	q2="$(get_query_id "SELECT count(*) FROM pgb_test_tbl WHERE id > 102")"
	q3="$(get_query_id "SELECT max(id) FROM pgb_test_tbl WHERE id < 103")"

	psql_su -c "SELECT pgbreaker.trip($q1);" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q2, db_name => 'postgres', role_name => 'app_user', max_concurrency => 3);" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q3, max_qps => 20, burst => 5, shadow => true);" >/dev/null

	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "3" "3 distinct persisted rules created"

	persist_file="$PRIMARY_DATA/pg_stat/pgbreaker.rules"
	if [ ! -s "$persist_file" ]; then
		fail "Persistence file '$persist_file' missing or empty"
	fi

	before_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"

	# 9a. Restart PG and verify exact rule restoration + immediate enforcement.
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w restart >/dev/null

	after_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"
	assert_eq "$after_rules" "$before_rules" "all 3 rules preserved identically across pg_ctl restart"
	assert_all_active_zero "post-restart active_count"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 101;" out rc
	assert_eq "$rc" "3" "persisted trip rule enforces immediately after restart"
	assert_contains "$out" "53P01" "post-restart rejection SQLSTATE 53P01"

	# 9b. Corrupt-File Fail-Open (flip 1 byte -> CRC32C checksum mismatch).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	python3 -c '
import sys
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
data[-1] ^= 0xFF
open(p, "wb").write(data)
' "$persist_file"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "CRC-corrupt file emits WARNING"
	assert_contains "$new_logs" "CRC32C checksum mismatch" "CRC-corrupt file logs exact CRC reason"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "CRC-corrupt file fails open with 0 rules"

	# 9c. Truncated-File Fail-Open (5 garbage bytes).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	printf 'BAD!!' > "$persist_file"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "truncated file emits WARNING"
	assert_contains "$new_logs" "truncated header" "truncated file logs exact header reason"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "truncated file fails open with 0 rules"

	# Clean up corrupt file by rewriting clean empty ruleset.
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# 9d. Un-preloaded safety check: when pgbreaker is NOT in shared_preload_libraries,
	# mutating APIs AND views must fail cleanly with SQLSTATE 55000 (no silent lie or crash).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_shared_preload "$PRIMARY_DATA/postgresql.conf" ""
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT pgbreaker.trip(12345);" out rc
	assert_eq "$rc" "3" "trip() fails cleanly when not preloaded"
	assert_contains "$out" "55000" "un-preloaded trip() SQLSTATE 55000"
	assert_contains "$out" "shared_preload_libraries" "un-preloaded trip() mentions shared_preload_libraries"

	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT * FROM pgbreaker.rules;" out rc
	assert_eq "$rc" "3" "pgbreaker.rules fails cleanly when not preloaded"
	assert_contains "$out" "55000" "un-preloaded rules view SQLSTATE 55000"

	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SELECT * FROM pgbreaker.status;" out rc
	assert_eq "$rc" "3" "pgbreaker.status fails cleanly when not preloaded"
	assert_contains "$out" "55000" "un-preloaded status view SQLSTATE 55000"

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_shared_preload "$PRIMARY_DATA/postgresql.conf" "pgbreaker"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	pass_suite "Test 9: Restart persistence (3 rules restored verbatim), Fail-Open corrupt recovery & un-preloaded 55000 guard"
}

# -------------------------------------------------------------------------
# Test 10: Read-Only Hot Standby Local Trip (pg_basebackup)
# -------------------------------------------------------------------------
test_10_standby_local_trip() {
	if [ ! -x "$PGBIN/pg_basebackup" ]; then
		echo "  [SKIP] Test 10: pg_basebackup not available"
		return 0
	fi

	local qid out rc

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 200")"

	"$PGBIN/pg_basebackup" -h 127.0.0.1 -p "$PRIMARY_PORT" -U "$SUPERUSER" \
		-D "$STANDBY_DATA" -R -X stream --checkpoint=fast >/dev/null 2>&1

	cat >> "$STANDBY_DATA/postgresql.conf" <<EOF
port = $STANDBY_PORT
unix_socket_directories = '$SOCK_DIR'
hot_standby = on
shared_preload_libraries = 'pgbreaker'
compute_query_id = 'on'
logging_collector = off
EOF

	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -l "$STANDBY_LOG" -w start >/dev/null

	assert_eq "$(psql_standby_su -c "SELECT pg_is_in_recovery();")" "t" "standby is in read-only hot standby recovery"

	# Both primary and standby allow query initially.
	assert_eq "$(psql_standby_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 200;")" "row-200" "standby allows query before trip"

	# Trip query directly on the READ-ONLY STANDBY!
	out="$(psql_standby_su -c "SELECT pgbreaker.trip($qid);")"
	assert_eq "$out" "1" "pgbreaker.trip() succeeded directly on read-only hot standby"

	# Standby rejects app_user; primary remains completely unaffected!
	run_sql_capture "$STANDBY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 200;" out rc
	assert_eq "$rc" "3" "standby rejects tripped query for non-superuser"
	assert_contains "$out" "53P01" "standby rejection SQLSTATE 53P01"

	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "primary remains unaffected (strictly node-local)"
	assert_eq "$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 200;")" "row-200" "primary still executes query normally"

	# Standby persisted its local rule and restores it across standby restart!
	if [ ! -s "$STANDBY_DATA/pg_stat/pgbreaker.rules" ]; then
		fail "standby local persistence file missing"
	fi
	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -l "$STANDBY_LOG" -w restart >/dev/null
	assert_eq "$(psql_standby_su -c "SELECT rule_count FROM pgbreaker.status;")" "1" "standby restored persisted local rule across restart"
	run_sql_capture "$STANDBY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 200;" out rc
	assert_eq "$rc" "3" "standby still enforces tripped rule after restart"
	assert_contains "$out" "53P01" "standby post-restart SQLSTATE 53P01"

	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -w stop >/dev/null
	pass_suite "Test 10: Read-only hot standby local trip(), node-local isolation, and standby restart persistence"
}

# -------------------------------------------------------------------------
# Test 11: pgbench Micro-Benchmark
# -------------------------------------------------------------------------
run_pgbench_case() {
	local label="$1"
	local out tps lat

	# Warm up shared buffers and backend caches.
	"$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user \
		-S -M prepared -c "$BENCH_CLIENTS" -j "$BENCH_THREADS" -T "$BENCH_WARMUP" \
		benchdb >/dev/null 2>&1

	out="$("$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user \
		-S -M prepared -c "$BENCH_CLIENTS" -j "$BENCH_THREADS" -T "$BENCH_SECONDS" \
		benchdb 2>&1)"

	tps="$(printf '%s\n' "$out" | sed -nE 's/^tps = ([0-9.]+).*/\1/p' | head -n 1)"
	lat="$(printf '%s\n' "$out" | sed -nE 's/^latency average = ([0-9.]+) ms.*/\1/p' | head -n 1)"
	if [ -z "$tps" ] || [ -z "$lat" ]; then
		fail "Failed to parse pgbench output for '$label': $out"
	fi
	printf '%s|%s' "$tps" "$lat"
}

test_11_pgbench_microbenchmark() {
	if [ "$SKIP_BENCH" = "1" ]; then
		echo "  [SKIP] Test 11: pgbench micro-benchmark skipped (SKIP_BENCH=1)"
		return 0
	fi

	local res_vanilla res_zero res_100_nomatch res_100_conc res_100_qps
	local tps_v lat_v tps_0 lat_0 tps_nm lat_nm tps_mc lat_mc tps_mq lat_mq
	local bench_qid i

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	psql_su -c "CREATE DATABASE benchdb;" >/dev/null
	"$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -i -s 1 benchdb >/dev/null 2>&1
	psql_su_db benchdb -c "GRANT SELECT ON pgbench_accounts, pgbench_branches, pgbench_tellers, pgbench_history TO app_user;" >/dev/null

	# pgbench -S -M prepared uses a parameterized query (aid = $1), so extract its Param query_id.
	bench_qid="$(psql_su_db benchdb <<'SQL' | sed -nE 's/.*Query Identifier:[[:space:]]*(-?[0-9]+).*/\1/p' | head -n 1
PREPARE pgb_bench_probe(int) AS SELECT abalance FROM pgbench_accounts WHERE aid = $1;
EXPLAIN (VERBOSE) EXECUTE pgb_bench_probe(1);
SQL
)"
	if [ -z "$bench_qid" ]; then
		fail "Test 11: could not extract pgbench prepared Query Identifier"
	fi

	# Case 1: Vanilla PG (shared_preload_libraries = '', compute_query_id = 'on').
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_shared_preload "$PRIMARY_DATA/postgresql.conf" ""
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	res_vanilla="$(run_pgbench_case "vanilla")"
	tps_v="${res_vanilla%%|*}"
	lat_v="${res_vanilla##*|}"

	# Reload with pgbreaker enabled.
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_shared_preload "$PRIMARY_DATA/postgresql.conf" "pgbreaker"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	# Case 2: pgbreaker loaded, 0 rules (fast-path bypass).
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	res_zero="$(run_pgbench_case "pgbreaker_0_rules")"
	tps_0="${res_zero%%|*}"
	lat_0="${res_zero##*|}"

	# Case 3: pgbreaker loaded, 100 active non-matching rules.
	psql_su >/dev/null <<'SQL'
SELECT pgbreaker.set_rule(query_id => (1000000 + g)::bigint, max_concurrency => 50)
FROM generate_series(1, 100) AS g;
SQL
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "100" "benchmark setup: 100 non-matching rules"
	res_100_nomatch="$(run_pgbench_case "pgbreaker_100_nomatch")"
	tps_nm="${res_100_nomatch%%|*}"
	lat_nm="${res_100_nomatch##*|}"

	# Case 4: pgbreaker loaded, 100 active rules (99 non-matching + 1 matching concurrency rule).
	psql_su -c "SELECT pgbreaker.remove_rule((SELECT max(rule_id) FROM pgbreaker.rules));" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $bench_qid, max_concurrency => 1000);" >/dev/null
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "100" "benchmark setup: 100 rules (matching concurrency)"
	res_100_conc="$(run_pgbench_case "pgbreaker_100_match_conc")"
	tps_mc="${res_100_conc%%|*}"
	lat_mc="${res_100_conc##*|}"
	assert_all_active_zero "after pgbench matching concurrency benchmark"

	# Verify matching rule actually intercepted every pgbench execution!
	local bench_hits
	bench_hits="$(psql_su -c "SELECT hits_total FROM pgbreaker.rules WHERE query_id = $bench_qid;")"
	assert_ge "$bench_hits" "1000" "pgbench matching concurrency rule intercepted queries (hits=$bench_hits)"

	# Case 5: pgbreaker loaded, 100 active rules (99 non-matching + 1 matching GCRA QPS rule).
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $bench_qid, max_concurrency => -1, max_qps => 10000000, burst => 1000000);" >/dev/null
	psql_su -c "SELECT pgbreaker.reset_stats();" >/dev/null
	res_100_qps="$(run_pgbench_case "pgbreaker_100_match_qps")"
	tps_mq="${res_100_qps%%|*}"
	lat_mq="${res_100_qps##*|}"
	local gcra_hits
	gcra_hits="$(psql_su -c "SELECT hits_total FROM pgbreaker.rules WHERE query_id = $bench_qid;")"
	assert_ge "$gcra_hits" "1000" "pgbench matching GCRA rule intercepted queries (hits=$gcra_hits)"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	python3 - "$tps_v" "$lat_v" "$tps_0" "$lat_0" "$tps_nm" "$lat_nm" "$tps_mc" "$lat_mc" "$tps_mq" "$lat_mq" \
		"$BENCH_CLIENTS" "$BENCH_THREADS" "$BENCH_SECONDS" "$bench_hits" "$gcra_hits" <<'PY'
import sys

tps_v, lat_v = float(sys.argv[1]), float(sys.argv[2])
cases = [
    ("Vanilla PG (compute_query_id=on)", tps_v, lat_v),
    ("pgbreaker (0 rules, fast-path)", float(sys.argv[3]), float(sys.argv[4])),
    ("pgbreaker (100 non-matching rules)", float(sys.argv[5]), float(sys.argv[6])),
    ("pgbreaker (100 rules, match conc)", float(sys.argv[7]), float(sys.argv[8])),
    ("pgbreaker (100 rules, match GCRA)", float(sys.argv[9]), float(sys.argv[10])),
]
c, j, t, conc_hits, gcra_hits = sys.argv[11], sys.argv[12], sys.argv[13], sys.argv[14], sys.argv[15]

print(f"  [BENCH] pgbench -S -M prepared -c {c} -j {j} -T {t}s (non-superuser, conc_hits={conc_hits}, gcra_hits={gcra_hits})")
print(f"  {'Scenario':<38} {'TPS':>12} {'Avg Lat (ms)':>14} {'TPS Delta':>12}")
print(f"  {'-'*38} {'-'*12} {'-'*14} {'-'*12}")
for name, tps, lat in cases:
    delta = ((tps - tps_v) / tps_v) * 100.0
    print(f"  {name:<38} {tps:>12.1f} {lat:>14.3f} {delta:>+11.2f}%")
PY

	pass_suite "Test 11: pgbench micro-benchmark completed cleanly (active_count=0)"
}

# -------------------------------------------------------------------------
# Run All Suites
# -------------------------------------------------------------------------

test_01_basic_api
test_02_shadow_and_enforce
test_03_sighup_bypass
test_04_exemptions_auth_precedence
test_05_concurrency_limit
test_06_zero_leak_chaos
test_07_extended_query_and_prepare
test_08_gcra_qps
test_09_persistence_and_fail_open
test_10_standby_local_trip
test_11_pgbench_microbenchmark

echo "=== ALL $PASS_COUNT PG SUITES PASSED ($ASSERT_COUNT assertions, 0 leaks) ==="
