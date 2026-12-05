#!/usr/bin/env bash
#-------------------------------------------------------------------------
#
# tests/pg/run_pg_tests.sh
#    End-to-end PostgreSQL integration, zero-leak chaos, durability,
#    hot-standby, and pgbench micro-benchmark suite for pgbreaker.
#
# Usage:
#    PG_CONFIG=pg_config bash tests/pg/run_pg_tests.sh
#    SKIP_BENCH=1 bash tests/pg/run_pg_tests.sh
#
# Copyright (c) 2026, pgbreaker contributors
#
#-------------------------------------------------------------------------

set -euo pipefail

# H6 & Python hygiene: prevent inherited libpq or Python env vars from
# redirecting connections to external TCP servers or stripping checks.
unset PGHOSTADDR PGSERVICE PGSERVICEFILE PGHOST PGPORT PGDATABASE PGUSER PGPASSFILE PGPASSWORD PGOPTIONS
unset PYTHONOPTIMIZE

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
PGLIBDIR="$("$PG_CONFIG" --libdir)"
PG_VERSION="$("$PG_CONFIG" --version)"
PG_MAJOR="$(printf '%s' "$PG_VERSION" | sed -E 's/^PostgreSQL ([0-9]+).*/\1/')"

for bin in initdb pg_ctl psql; do
	if [ ! -x "$PGBIN/$bin" ]; then
		echo "ERROR: Required PostgreSQL binary '$PGBIN/$bin' not found." >&2
		exit 1
	fi
done

if [ "$SKIP_BENCH" != "1" ] && [ ! -x "$PGBIN/pgbench" ]; then
	echo "ERROR: Required PostgreSQL binary '$PGBIN/pgbench' not found (set SKIP_BENCH=1 to skip benchmark)." >&2
	exit 1
fi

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
# Test Harness State & Signal Hygiene
# -------------------------------------------------------------------------

TMPDIR_ROOT="$(mktemp -d /tmp/pgbreaker-pgtest-XXXXXX)"
SOCK_DIR="$TMPDIR_ROOT/sock"
PRIMARY_DATA="$TMPDIR_ROOT/primary"
PRIMARY_LOG="$TMPDIR_ROOT/primary.log"
STANDBY_DATA="$TMPDIR_ROOT/standby"
STANDBY_LOG="$TMPDIR_ROOT/standby.log"
PY_CHECKS_FILE="$TMPDIR_ROOT/py_checks.cnt"
mkdir -p "$SOCK_DIR"

# Private Unix-socket-only ports (listen_addresses = '', zero TCP listeners).
PRIMARY_PORT=55432
STANDBY_PORT=55433

# Dedicated bootstrap superuser name (never collides with host login or fixture roles).
SUPERUSER="pgb_bootstrap_su"
PASS_COUNT=0
ASSERT_COUNT=0

stop_cluster_checked() {
	local datadir="$1"
	local label="$2"
	local pid=""

	if [ ! -f "$datadir/postmaster.pid" ]; then
		return 0
	fi
	pid="$(head -n 1 "$datadir/postmaster.pid" 2>/dev/null || true)"
	"$PGBIN/pg_ctl" -D "$datadir" -m immediate stop >/dev/null 2>&1 || true
	if [ -n "$pid" ] && [[ "$pid" =~ ^[0-9]+$ ]] && kill -0 "$pid" 2>/dev/null; then
		echo "ERROR: cleanup failed to stop $label postmaster (pid=$pid); preserving $TMPDIR_ROOT" >&2
		return 1
	fi
	return 0
}

cleanup() {
	set +e
	local keep_dirty=0

	if [ -d "$PRIMARY_DATA/pg_stat" ]; then
		chmod 700 "$PRIMARY_DATA/pg_stat" >/dev/null 2>&1 || true
	fi
	stop_cluster_checked "$STANDBY_DATA" "standby" || keep_dirty=1
	stop_cluster_checked "$PRIMARY_DATA" "primary" || keep_dirty=1

	if [ "$keep_dirty" -ne 0 ]; then
		return
	fi
	if [ "${KEEP_TMP:-0}" != "1" ]; then
		rm -rf "$TMPDIR_ROOT"
	else
		echo "Preserved temp directory: $TMPDIR_ROOT"
	fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# -------------------------------------------------------------------------
# Portable libpq Python Helper (stdlib ctypes + libpq; PG 14-18)
# -------------------------------------------------------------------------

LIBPQ_HELPER="$TMPDIR_ROOT/pgb_libpq.py"
cat > "$LIBPQ_HELPER" <<'PY'
import ctypes
import ctypes.util
import os
import sys

PGRES_COMMAND_OK = 1
PGRES_TUPLES_OK = 2
CONNECTION_OK = 0
PG_DIAG_SQLSTATE = ord('C')
PG_DIAG_MESSAGE_PRIMARY = ord('M')
PG_DIAG_MESSAGE_DETAIL = ord('D')


class Checker:
    """Explicit assertion tracker immune to PYTHONOPTIMIZE."""

    def __init__(self, count_file=None):
        self.count = 0
        self.count_file = count_file

    def check(self, cond, msg):
        self.count += 1
        if not cond:
            raise AssertionError(msg)

    def flush(self):
        if self.count_file:
            with open(self.count_file, "w", encoding="utf-8") as fh:
                fh.write(f"{self.count}\n")


def load_libpq(libdir):
    candidates = [
        os.path.join(libdir, "libpq.so.5"),
        os.path.join(libdir, "libpq.so"),
        os.path.join(libdir, "libpq.5.dylib"),
        os.path.join(libdir, "libpq.dylib"),
        ctypes.util.find_library("pq"),
        "libpq.so.5",
        "libpq.so",
    ]
    for cand in candidates:
        if not cand:
            continue
        try:
            lib = ctypes.CDLL(cand)
            break
        except OSError:
            continue
    else:
        raise RuntimeError(f"Could not load libpq from {candidates}")

    lib.PQconnectdb.argtypes = [ctypes.c_char_p]
    lib.PQconnectdb.restype = ctypes.c_void_p
    lib.PQstatus.argtypes = [ctypes.c_void_p]
    lib.PQstatus.restype = ctypes.c_int
    lib.PQerrorMessage.argtypes = [ctypes.c_void_p]
    lib.PQerrorMessage.restype = ctypes.c_char_p
    lib.PQfinish.argtypes = [ctypes.c_void_p]
    lib.PQfinish.restype = None

    lib.PQexec.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.PQexec.restype = ctypes.c_void_p
    lib.PQsendQuery.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.PQsendQuery.restype = ctypes.c_int
    lib.PQgetResult.argtypes = [ctypes.c_void_p]
    lib.PQgetResult.restype = ctypes.c_void_p

    lib.PQexecParams.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_int,
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_int,
    ]
    lib.PQexecParams.restype = ctypes.c_void_p

    lib.PQresultStatus.argtypes = [ctypes.c_void_p]
    lib.PQresultStatus.restype = ctypes.c_int
    lib.PQresultErrorField.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.PQresultErrorField.restype = ctypes.c_char_p
    lib.PQresultErrorMessage.argtypes = [ctypes.c_void_p]
    lib.PQresultErrorMessage.restype = ctypes.c_char_p
    lib.PQntuples.argtypes = [ctypes.c_void_p]
    lib.PQntuples.restype = ctypes.c_int
    lib.PQnfields.argtypes = [ctypes.c_void_p]
    lib.PQnfields.restype = ctypes.c_int
    lib.PQgetvalue.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    lib.PQgetvalue.restype = ctypes.c_char_p
    lib.PQgetisnull.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    lib.PQgetisnull.restype = ctypes.c_int
    lib.PQclear.argtypes = [ctypes.c_void_p]
    lib.PQclear.restype = None
    return lib


class PgConn:
    def __init__(self, lib, conninfo):
        self.lib = lib
        self.conn = lib.PQconnectdb(conninfo.encode("utf-8"))
        if not self.conn or lib.PQstatus(self.conn) != CONNECTION_OK:
            msg = lib.PQerrorMessage(self.conn).decode("utf-8", "replace") if self.conn else "null conn"
            if self.conn:
                lib.PQfinish(self.conn)
            raise RuntimeError(f"PQconnectdb failed: {msg}")

    def close(self):
        if self.conn:
            self.lib.PQfinish(self.conn)
            self.conn = None

    def _decode_res(self, res):
        if not res:
            msg = self.lib.PQerrorMessage(self.conn).decode("utf-8", "replace") if self.conn else "null res"
            return (False, [], "", msg, "")
        try:
            st = self.lib.PQresultStatus(res)
            if st in (PGRES_COMMAND_OK, PGRES_TUPLES_OK):
                rows = []
                if st == PGRES_TUPLES_OK:
                    nt = self.lib.PQntuples(res)
                    nf = self.lib.PQnfields(res)
                    for r in range(nt):
                        row = []
                        for c in range(nf):
                            if self.lib.PQgetisnull(res, r, c):
                                row.append(None)
                            else:
                                row.append(self.lib.PQgetvalue(res, r, c).decode("utf-8", "replace"))
                        rows.append(row)
                return (True, rows, "", "", "")
            state = self.lib.PQresultErrorField(res, PG_DIAG_SQLSTATE)
            msg = self.lib.PQresultErrorField(res, PG_DIAG_MESSAGE_PRIMARY)
            det = self.lib.PQresultErrorField(res, PG_DIAG_MESSAGE_DETAIL)
            full = self.lib.PQresultErrorMessage(res)
            return (
                False,
                [],
                state.decode("utf-8", "replace") if state else "",
                msg.decode("utf-8", "replace") if msg else (full.decode("utf-8", "replace") if full else ""),
                det.decode("utf-8", "replace") if det else "",
            )
        finally:
            self.lib.PQclear(res)

    def exec_raw(self, sql):
        return self._decode_res(self.lib.PQexec(self.conn, sql.encode("utf-8")))

    def exec_send_all(self, sql):
        """Send query and collect every PGresult (preserves FATAL 57P01 before EOF)."""
        if self.lib.PQsendQuery(self.conn, sql.encode("utf-8")) != 1:
            msg = self.lib.PQerrorMessage(self.conn).decode("utf-8", "replace")
            return [(False, [], "", msg, "")]
        results = []
        while True:
            res = self.lib.PQgetResult(self.conn)
            if not res:
                break
            results.append(self._decode_res(res))
        return results

    def exec_ok(self, sql):
        ok, rows, st, msg, det = self.exec_raw(sql)
        if not ok:
            raise AssertionError(f"SQL failed unexpectedly: {sql!r} -> [{st}] {msg} | {det}")
        return rows

    def scalar(self, sql):
        rows = self.exec_ok(sql)
        return rows[0][0] if rows and rows[0] else None

    def exec_params_raw(self, sql, params):
        n = len(params)
        arr_type = ctypes.c_char_p * n
        vals = arr_type(*[None if p is None else str(p).encode("utf-8") for p in params])
        res = self.lib.PQexecParams(self.conn, sql.encode("utf-8"), n, None, vals, None, None, 0)
        return self._decode_res(res)
PY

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

is_int() {
	[[ "$1" =~ ^-?[0-9]+$ ]]
}

add_py_checks() {
	local n
	if [ ! -f "$PY_CHECKS_FILE" ]; then
		fail "Internal error: Python helper did not flush check count to $PY_CHECKS_FILE"
	fi
	n="$(cat "$PY_CHECKS_FILE")"
	rm -f "$PY_CHECKS_FILE"
	if ! is_int "$n"; then
		fail "Internal error: non-integer Python check count '$n'"
	fi
	ASSERT_COUNT=$((ASSERT_COUNT + n))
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
	if ! is_int "$actual" || ! is_int "$min_val"; then
		fail "$msg (non-integer operand: actual='$actual', min='$min_val')"
	fi
	if ! [ "$actual" -ge "$min_val" ]; then
		fail "$msg (expected >= $min_val, actual=$actual)"
	fi
}

assert_le() {
	local actual="$1"
	local max_val="$2"
	local msg="$3"
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	if ! is_int "$actual" || ! is_int "$max_val"; then
		fail "$msg (non-integer operand: actual='$actual', max='$max_val')"
	fi
	if ! [ "$actual" -le "$max_val" ]; then
		fail "$msg (expected <= $max_val, actual=$actual)"
	fi
}

now_ms() {
	python3 -E -c 'import time; print(int(time.monotonic() * 1000))'
}

set_pg_conf_guc() {
	local conf="$1"
	local key="$2"
	local val="$3"
	python3 -E - "$conf" "$key" "$val" <<'PY'
import re, sys
path, key, val = sys.argv[1], sys.argv[2], sys.argv[3]
txt = open(path, "r", encoding="utf-8").read()
pat = re.compile(rf"^{re.escape(key)}\s*=.*$", flags=re.M)
line = f"{key} = {val}"
if pat.search(txt):
    txt = pat.sub(line, txt)
else:
    txt = txt.rstrip("\n") + "\n" + line + "\n"
open(path, "w", encoding="utf-8").write(txt)
PY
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
	local deadline cur=""

	deadline=$(( $(now_ms) + timeout_ms ))
	while [ "$(now_ms)" -lt "$deadline" ]; do
		cur="$(PGOPTIONS="-c statement_timeout=2000" psql_su -c "SELECT COALESCE((SELECT active_count FROM pgbreaker.rules WHERE rule_id = $rule_id), -1)")"
		if [ "$cur" = "$expected" ]; then
			return 0
		fi
		sleep 0.05
	done
	fail "Timed out waiting for rule_id=$rule_id active_count=$expected (last='$cur')"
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
	local deadline val=""

	psql_su -c "SELECT pg_reload_conf();" >/dev/null
	deadline=$(( $(now_ms) + 3000 ))
	while [ "$(now_ms)" -lt "$deadline" ]; do
		val="$(PGOPTIONS="-c statement_timeout=2000" psql_su -c "SHOW $setting;")"
		if [ "$val" = "$expected" ]; then
			return 0
		fi
		sleep 0.05
	done
	fail "Timed out waiting for GUC $setting=$expected after reload (last='$val')"
}

# -------------------------------------------------------------------------
# Cluster Initialization (Unix-socket only, default compute_query_id='auto')
# -------------------------------------------------------------------------

echo "=== pgbreaker PostgreSQL Integration, Chaos & Benchmark Suite ==="
echo "PostgreSQL: $PG_VERSION (major=$PG_MAJOR, socket-only port=$PRIMARY_PORT)"

"$PGBIN/initdb" -D "$PRIMARY_DATA" -U "$SUPERUSER" --auth=trust --encoding=UTF8 --locale=C >/dev/null 2>&1
PRIMARY_DATA_REAL="$(python3 -E -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$PRIMARY_DATA")"

cat >> "$PRIMARY_DATA/postgresql.conf" <<EOF
listen_addresses = ''
port = $PRIMARY_PORT
unix_socket_directories = '$SOCK_DIR'
max_connections = 64
shared_preload_libraries = 'pgbreaker'
wal_level = 'replica'
max_wal_senders = 4
hot_standby = on
logging_collector = off
log_min_messages = warning
log_min_error_statement = error
EOF

cat >> "$PRIMARY_DATA/pg_hba.conf" <<EOF
local replication $SUPERUSER trust
EOF

"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

# H6: Prove we are talking exclusively to our isolated Unix-socket cluster (zero TCP).
assert_eq "$(psql_su -c "SELECT inet_server_addr() IS NULL;")" "t" "H6: primary connected over Unix socket (inet_server_addr IS NULL)"
assert_eq "$(psql_su -c "SHOW data_directory;")" "$PRIMARY_DATA_REAL" "H6: connected to isolated temp PRIMARY_DATA"

# M12: Verify compute_query_id defaults to 'auto' (EnableQueryId() activates query_id).
assert_eq "$(psql_su -c "SHOW compute_query_id;")" "auto" "M12: primary runs with default compute_query_id='auto'"

# Prepare test roles, databases, and tables.
psql_su <<'SQL'
CREATE ROLE app_user LOGIN NOSUPERUSER;
CREATE ROLE app_user2 LOGIN NOSUPERUSER;
CREATE ROLE stats_user LOGIN NOSUPERUSER;
CREATE ROLE monitor_user LOGIN NOSUPERUSER;
CREATE ROLE reserved_user LOGIN NOSUPERUSER;
CREATE ROLE dyn_user LOGIN NOSUPERUSER;
GRANT pg_read_all_stats TO stats_user;
GRANT pg_monitor TO monitor_user;
CREATE DATABASE appdb;
CREATE DATABASE privdb;
CREATE TABLE pgb_test_tbl (id int PRIMARY KEY, val text);
INSERT INTO pgb_test_tbl SELECT g, 'row-' || g FROM generate_series(1, 20000) AS g;
ANALYZE pgb_test_tbl;
GRANT SELECT ON pgb_test_tbl TO PUBLIC;
SQL

if [ "$PG_MAJOR" -ge 16 ]; then
	psql_su -c "GRANT pg_use_reserved_connections TO reserved_user;" >/dev/null
fi

# -------------------------------------------------------------------------
# Test 1: Basic API, Validation, Idempotency (H1), Non-Transactional (M10),
#         and Deterministic reset_stats() (L19)
# -------------------------------------------------------------------------
test_01_basic_api() {
	local out rc r1 r1_up r2 drop_rid removed cleared status_row
	local q1 q2 ep_before ep_after bad_call

	psql_su -c "CREATE EXTENSION pgbreaker;" >/dev/null

	# Verify all 8 columns of pgbreaker.status (including rule_epoch=1, persisted=t).
	status_row="$(psql_su -c "SELECT enabled, shadow, log_rejects, rule_epoch, rule_count, max_rules, persisted, persist_path FROM pgbreaker.status;")"
	assert_eq "$status_row" "t|f|f|1|0|1024|t|$PRIMARY_DATA_REAL/pg_stat/pgbreaker.rules" "initial 8-column status view values"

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

	# H1: Idempotent no-op set_rule() must NOT bump rule_epoch.
	ep_before="$(psql_su -c "SELECT rule_epoch FROM pgbreaker.status;")"
	r1_up="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => 5, max_qps => 50, burst => 10, shadow => true);")"
	ep_after="$(psql_su -c "SELECT rule_epoch FROM pgbreaker.status;")"
	assert_eq "$r1_up" "$r1" "no-op set_rule() preserves rule_id"
	assert_eq "$ep_after" "$ep_before" "no-op set_rule() does not bump rule_epoch"

	# set_rule() with db_name and role_name resolves OIDs and names.
	r2="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $q2, db_name => 'postgres', role_name => 'app_user', max_concurrency => 3);")"
	assert_eq "$r2" "2" "second rule_id"
	out="$(psql_su -c "SELECT db_name, role_name, max_concurrency, max_qps FROM pgbreaker.rules WHERE rule_id = $r2;")"
	assert_eq "$out" "postgres|app_user|3|-1" "db_name and role_name resolved in rules view"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "2" "status rule_count=2"

	# trip(0), trip(NULL), and remove_rule(NULL) must be rejected (22023).
	for bad_call in \
		"SELECT pgbreaker.trip(0);" \
		"SELECT pgbreaker.trip(NULL);" \
		"SELECT pgbreaker.remove_rule(NULL);"
	do
		run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "$bad_call" out rc
		assert_eq "$rc" "3" "invalid null/zero call rejected: $bad_call"
		assert_contains "$out" "22023" "SQLSTATE 22023 for: $bad_call"
	done

	# Parameter validation errors (bounds + M8 explicit SQL NULL for scalar args).
	for bad_call in \
		"SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => -2);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, max_qps => 0);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, burst => -1);" \
		"SELECT pgbreaker.set_rule(query_id => NULL, max_concurrency => 1);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => NULL);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, max_qps => NULL);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, burst => NULL);" \
		"SELECT pgbreaker.set_rule(query_id => $q1, shadow => NULL);"
	do
		run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "$bad_call" out rc
		assert_eq "$rc" "3" "invalid set_rule rejected: $bad_call"
		assert_contains "$out" "22023" "invalid set_rule SQLSTATE 22023: $bad_call"
	done

	# Dropped role_oid must render NULL role_name in pgbreaker.rules without crashing.
	psql_su -c "CREATE ROLE pgb_temp_drop_role LOGIN NOSUPERUSER;" >/dev/null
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

	# M10: Control-plane mutations are non-transactional (survive ROLLBACK).
	psql_su >/dev/null <<SQL
BEGIN;
SELECT pgbreaker.trip($q2);
ROLLBACK;
SQL
	assert_eq "$(psql_su -c "SELECT count(*) FROM pgbreaker.rules WHERE query_id = $q2;")" "1" "M10: trip() inside rolled-back tx remains active"
	assert_eq "$(psql_su -c "SELECT persisted FROM pgbreaker.status;")" "t" "M10: rolled-back trip() remains persisted"

	# clear_rules()
	cleared="$(psql_su -c "SELECT pgbreaker.clear_rules();")"
	assert_eq "$cleared" "2" "clear_rules() returns exact cleared count"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "rule_count=0 after clear_rules()"

	# L19 + H1: Deterministic advisory-lock barrier for reset_stats() + live in-place policy edit!
	local lock_qid lock_rid
	lock_qid="$(get_query_id "SELECT pg_advisory_lock(900101), pg_advisory_unlock(900101)")"
	lock_rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $lock_qid, max_concurrency => 2);")"

	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$lock_qid" "$lock_rid" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, qid, rid, cfile = sys.argv[2:9]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app_probe = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
app_bg_err = []

try:
    # 1. Warm 1 completed hit so hits_total == 1.
    app_probe.exec_ok("SELECT pg_advisory_lock(900101), pg_advisory_unlock(900101);")
    app_probe.exec_ok("SET lock_timeout = '2s';")

    # 2. Hold advisory lock 900101 from superuser, then run app_user holder blocking on it.
    su_lock.exec_ok("SELECT pg_advisory_lock(900101);")

    def run_holder():
        c = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
        try:
            c.exec_ok("SELECT pg_advisory_lock(900101), pg_advisory_unlock(900101);")
        except Exception as exc:
            app_bg_err.append(str(exc))
        finally:
            c.close()

    t = threading.Thread(target=run_holder)
    t.start()

    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        ac = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};")
        if ac == "1":
            break
        time.sleep(0.02)
    before_reset = su_conn.scalar(f"SELECT active_count || '|' || hits_total FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(before_reset == "1|2", f"expected active=1 hits=2 before reset_stats, got {before_reset}")

    # 3. reset_stats() zeroes cumulative counters ONLY and preserves live active_count == 1!
    su_conn.exec_ok("SELECT pgbreaker.reset_stats();")
    row = su_conn.scalar(
        f"SELECT active_count || '|' || hits_total || '|' || rejects_total || '|' || shadows_total "
        f"FROM pgbreaker.rules WHERE rule_id = {rid};"
    )
    chk.check(row == "1|0|0|0", f"reset_stats failed to preserve active_count: {row}")

    # 4. H1: Live policy edit (max_concurrency 2 -> 1) while holder is active MUST preserve active_count == 1!
    ep0 = int(su_conn.scalar("SELECT rule_epoch FROM pgbreaker.status;"))
    new_rid = su_conn.scalar(f"SELECT pgbreaker.set_rule(query_id => {qid}, max_concurrency => 1);")
    ep1 = int(su_conn.scalar("SELECT rule_epoch FROM pgbreaker.status;"))
    chk.check(new_rid == rid, f"live edit changed rule_id: {new_rid} != {rid}")
    chk.check(ep1 == ep0 + 1, f"live edit did not bump epoch: {ep0} -> {ep1}")
    live_ac = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(live_ac == "1", f"H1: live policy edit zeroed active_count: {live_ac}")

    # 2nd concurrent app_user query must reject immediately with 53P01 (lock_timeout prevents hang on regression).
    ok, _, st, _, det = app_probe.exec_raw("SELECT pg_advisory_lock(900101), pg_advisory_unlock(900101);")
    chk.check((not ok) and st == "53P01" and "reason=concurrency_limit" in det,
              f"H1: 2nd query not rejected under live cap=1: ok={ok} st={st} det={det}")

    # Release barrier -> holder completes -> active_count returns to 0!
    su_lock.exec_ok("SELECT pg_advisory_unlock(900101);")
    t.join(timeout=5.0)
    chk.check((not t.is_alive()) and (not app_bg_err), f"holder error: {app_bg_err}")
    final_ac = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(final_ac == "0", f"expected active_count=0 after release, got {final_ac}")
    chk.flush()
finally:
    su_lock.close()
    app_probe.close()
    su_conn.close()
PY
	add_py_checks

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 1: Basic API, validation (trip(0)/NULL), H1 no-op & live edit, M10 rollback durability, L19 deterministic reset_stats"
}

# -------------------------------------------------------------------------
# Test 2: Enforcement vs Shadow Mode & emit_log_hook Bounded Reject Logs (M7)
# -------------------------------------------------------------------------
test_02_shadow_and_enforce() {
	local qid rid out rc row log_before new_logs total_hits err_hits max_allowed

	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 7")"

	# 2a. Per-rule shadow=true with max_concurrency=0.
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 0, shadow => true);")"
	out="$(psql_user app_user -c "SELECT val FROM pgb_test_tbl WHERE id = 7;")"
	assert_eq "$out" "row-7" "per-rule shadow=true allows query"
	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total, shadows_total FROM pgbreaker.rules WHERE rule_id = $rid;")"
	assert_eq "$row" "0|1|0|1" "per-rule shadow counters"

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

	psql_su -c "ALTER SYSTEM SET pgbreaker.shadow = off;" >/dev/null
	reload_conf_and_wait "pgbreaker.shadow" "off"

	# 2d. M7: emit_log_hook suppresses server-side 53P01 ERROR log storms;
	#     prove exact rejects_total delta == 30 on both off & on runs + monotonic window cap.
	log_before="$(wc -l < "$PRIMARY_LOG")"
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
try:
    rej0 = int(su_conn.scalar(f"SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};"))
    for i in range(30):
        ok, _, st, _, _ = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 7;")
        chk.check((not ok) and st == "53P01", f"off-flood iter {i}: expected 53P01, got ok={ok} st={st}")
    rej1 = int(su_conn.scalar(f"SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};"))
    chk.check(rej1 - rej0 == 30, f"off-flood rejects_total delta expected 30, got {rej1 - rej0}")
    chk.flush()
finally:
    app.close()
    su_conn.close()
PY
	add_py_checks

	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	total_hits="$(printf '%s\n' "$new_logs" | grep -c "pgbreaker" || true)"
	assert_eq "$total_hits" "0" "M7: log_rejects=off emits 0 server log lines across 30 verified rejections"

	# Round 2 emit_log_hook origin guard: unrelated user 53P01 error MUST still be logged!
	log_before="$(wc -l < "$PRIMARY_LOG")"
	run_sql_capture "$PRIMARY_PORT" app_user postgres "DO \$\$ BEGIN RAISE EXCEPTION 'app 53P01 sentinel' USING ERRCODE = '53P01'; END \$\$;" out rc
	assert_eq "$rc" "3" "unrelated user 53P01 errored"
	assert_contains "$out" "53P01" "unrelated user error SQLSTATE 53P01"
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "app 53P01 sentinel" "emit_log_hook did NOT suppress non-pgbreaker 53P01 error"

	psql_su -c "ALTER SYSTEM SET pgbreaker.log_rejects = on;" >/dev/null
	reload_conf_and_wait "pgbreaker.log_rejects" "on"
	log_before="$(wc -l < "$PRIMARY_LOG")"

	max_allowed="$(python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
try:
    # Align near start of a CLOCK_MONOTONIC integer second to keep flood inside one bucket.
    frac = time.monotonic() % 1.0
    if frac > 0.15:
        time.sleep(1.02 - frac)

    rej0 = int(su_conn.scalar(f"SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};"))
    t0 = time.monotonic()
    for i in range(30):
        ok, _, st, _, _ = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 7;")
        chk.check((not ok) and st == "53P01", f"on-flood iter {i}: expected 53P01, got ok={ok} st={st}")
    t1 = time.monotonic()
    rej1 = int(su_conn.scalar(f"SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};"))
    chk.check(rej1 - rej0 == 30, f"on-flood rejects_total delta expected 30, got {rej1 - rej0}")
    # Exact monotonic second buckets touched by [t0, t1]: cap is 10 per second bucket.
    windows = int(t1) - int(t0) + 1
    chk.flush()
    print(windows * 10)
finally:
    app.close()
    su_conn.close()
PY
)"
	add_py_checks

	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	total_hits="$(printf '%s\n' "$new_logs" | grep -c "pgbreaker" || true)"
	err_hits="$(printf '%s\n' "$new_logs" | grep -c "ERROR:.*pgbreaker" || true)"
	assert_ge "$total_hits" "1" "M7: log_rejects=on emitted bounded reject LOG lines"
	assert_le "$total_hits" "$max_allowed" "M7: log_rejects=on stayed within 10/sec monotonic window cap (actual=$total_hits, max=$max_allowed)"
	assert_eq "$err_hits" "0" "M7: emit_log_hook suppressed server ERROR lines for 53P01"

	psql_su -c "ALTER SYSTEM SET pgbreaker.log_rejects = off;" >/dev/null
	reload_conf_and_wait "pgbreaker.log_rejects" "off"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	pass_suite "Test 2: Enforcement vs Shadow + M7 emit_log_hook (off: 0/30 lines; on: $total_hits/30 LOG lines <= $max_allowed, 0 ERROR lines)"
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
# Test 4: Authorization (M9/L7), Exemptions (L5/L17) & Rule Precedence
# -------------------------------------------------------------------------
test_04_exemptions_auth_precedence() {
	local out rc qid fn parallel_guc par_rid row acl_check

	# 4a. Catch-all trip (0, 0, 0) blocks app_user, NEVER blocks superuser or pg_use_reserved_connections.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, max_concurrency => 0);" >/dev/null

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
	assert_eq "$rc" "3" "non-superuser blocked by catch-all trip"
	assert_contains "$out" "53P01" "catch-all block SQLSTATE 53P01"

	out="$(psql_su -c "SELECT val FROM pgb_test_tbl WHERE id = 1;")"
	assert_eq "$out" "row-1" "superuser is hard-exempt from catch-all trip"

	# L5: Superuser running SET ROLE app_user MUST be enforced under effective role app_user!
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "SET ROLE app_user; SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
	assert_eq "$rc" "3" "L5: superuser with SET ROLE app_user is enforced"
	assert_contains "$out" "53P01" "L5: SET ROLE app_user rejected with 53P01"

	if [ "$PG_MAJOR" -ge 16 ]; then
		out="$(psql_user reserved_user -c "SELECT val FROM pgb_test_tbl WHERE id = 1;")"
		assert_eq "$out" "row-1" "pg_use_reserved_connections member is exempt (PG 16+)"

		# Live syscache invalidation on persistent dyn_user session!
		out="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U dyn_user -d postgres -X -t -A 2>&1 <<EOF
SELECT 'before_grant=' || val FROM pgb_test_tbl WHERE id = 1;
\! "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -c "GRANT pg_use_reserved_connections TO dyn_user;"
SELECT 'after_grant=' || val FROM pgb_test_tbl WHERE id = 1;
\! "$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -d postgres -X -q -c "REVOKE pg_use_reserved_connections FROM dyn_user;"
SELECT 'after_revoke=' || val FROM pgb_test_tbl WHERE id = 1;
EOF
)"
		assert_contains "$out" "after_grant=row-1" "dynamic GRANT pg_use_reserved_connections invalidates exemption cache live"
		local reject_cnt
		reject_cnt="$(printf '%s\n' "$out" | grep -c "pgbreaker: query rejected by circuit breaker" || true)"
		assert_eq "$reject_cnt" "2" "dyn_user rejected before GRANT and again after REVOKE on same session"

		# L5: WITH INHERIT FALSE does NOT exempt until SET ROLE pg_use_reserved_connections!
		psql_su -c "GRANT pg_use_reserved_connections TO dyn_user WITH INHERIT FALSE, SET TRUE;" >/dev/null
		run_sql_capture "$PRIMARY_PORT" dyn_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
		assert_eq "$rc" "3" "L5: WITH INHERIT FALSE does not exempt before SET ROLE"
		assert_contains "$out" "53P01" "L5: WITH INHERIT FALSE rejected with 53P01"

		out="$(psql_user dyn_user -c "SET ROLE pg_use_reserved_connections; SELECT val FROM pgb_test_tbl WHERE id = 1;")"
		assert_eq "$out" "row-1" "L5: SET ROLE pg_use_reserved_connections activates exemption"
		psql_su -c "REVOKE pg_use_reserved_connections FROM dyn_user;" >/dev/null
	fi

	# 4b. EXPLAIN-only is exempt; EXPLAIN ANALYZE is enforced.
	out="$(psql_user app_user -c "EXPLAIN SELECT val FROM pgb_test_tbl WHERE id = 1;")"
	assert_contains "$out" "pgb_test_tbl" "EXPLAIN-only exempt for non-superuser"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "EXPLAIN ANALYZE SELECT val FROM pgb_test_tbl WHERE id = 1;" out rc
	assert_eq "$rc" "3" "EXPLAIN ANALYZE is enforced (cannot bypass breaker)"
	assert_contains "$out" "53P01" "EXPLAIN ANALYZE rejection uses 53P01"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# 4c. L17: Parallel worker exemption: assert Workers Launched >= 1 AND leader charged exactly once!
	parallel_guc="debug_parallel_query"
	if [ "$PG_MAJOR" -lt 16 ]; then
		parallel_guc="force_parallel_mode"
	fi
	par_rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 1);")"
	out="$(psql_user app_user <<SQL
SET $parallel_guc = on;
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
EXPLAIN (ANALYZE) SELECT count(*) FROM pgb_test_tbl WHERE length(val) > 0;
SQL
)"
	assert_contains "$out" "Workers Launched:" "L17: parallel plan actually launched workers"
	if ! printf '%s\n' "$out" | grep -Eq 'Workers Launched:[[:space:]]*[1-9][0-9]*'; then
		fail "L17: expected Workers Launched >= 1 in EXPLAIN ANALYZE output: $out"
	fi
	ASSERT_COUNT=$((ASSERT_COUNT + 1))
	row="$(psql_su -c "SELECT active_count, hits_total, rejects_total FROM pgbreaker.rules WHERE rule_id = $par_rid;")"
	assert_eq "$row" "0|1|0" "L17: parallel leader charged exactly once (active=0, hits=1, rejects=0)"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# 4d. M9 & L7: Direct object ACL checks (independent of schema USAGE) + runtime privilege checks.
	for acl_check in \
		"SELECT has_schema_privilege('app_user', 'pgbreaker', 'USAGE');" \
		"SELECT has_table_privilege('app_user', 'pgbreaker.rules', 'SELECT');" \
		"SELECT has_table_privilege('app_user', 'pgbreaker.status', 'SELECT');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.trip(bigint)', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.set_rule(bigint,text,text,integer,integer,integer,boolean)', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.remove_rule(integer)', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.clear_rules()', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.reset_stats()', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.rules_view()', 'EXECUTE');" \
		"SELECT has_function_privilege('app_user', 'pgbreaker.status_view()', 'EXECUTE');"
	do
		assert_eq "$(psql_su -c "$acl_check")" "f" "M9 direct ACL revoked from app_user: $acl_check"
	done

	for fn in \
		"SELECT pgbreaker.trip(12345);" \
		"SELECT pgbreaker.set_rule(query_id => 12345, max_concurrency => 1);" \
		"SELECT pgbreaker.remove_rule(1);" \
		"SELECT pgbreaker.clear_rules();" \
		"SELECT pgbreaker.reset_stats();" \
		"SELECT * FROM pgbreaker.rules;" \
		"SELECT * FROM pgbreaker.status;" \
		"SELECT * FROM pgbreaker.rules_view();" \
		"SELECT * FROM pgbreaker.status_view();"
	do
		run_sql_capture "$PRIMARY_PORT" app_user postgres "$fn" out rc
		assert_eq "$rc" "3" "M9: unprivileged app_user blocked from: $fn"
		assert_contains "$out" "42501" "M9: SQLSTATE 42501 for: $fn"
	done

	# C-level superuser() defense-in-depth even after explicit GRANT USAGE + GRANT EXECUTE.
	psql_su -c "GRANT USAGE ON SCHEMA pgbreaker TO app_user; GRANT EXECUTE ON FUNCTION pgbreaker.trip(bigint) TO app_user;" >/dev/null
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT pgbreaker.trip(12345);" out rc
	assert_eq "$rc" "3" "C-level superuser() check blocks trip() even after GRANT EXECUTE"
	assert_contains "$out" "must be superuser to call pgbreaker.trip()" "C-level superuser() error message"
	psql_su -c "REVOKE EXECUTE ON FUNCTION pgbreaker.trip(bigint) FROM app_user; REVOKE USAGE ON SCHEMA pgbreaker FROM app_user;" >/dev/null

	# pg_read_all_stats role reads views and gets RELATIVE persist_path (no DataDir leak).
	out="$(psql_user stats_user -c "SELECT count(*) FROM pgbreaker.rules;")"
	assert_eq "$out" "0" "M9: pg_read_all_stats can read pgbreaker.rules"
	out="$(psql_user stats_user -c "SELECT persist_path FROM pgbreaker.status;")"
	assert_eq "$out" "pg_stat/pgbreaker.rules" "M9: pg_read_all_stats sees relative persist_path only"

	# pg_monitor (inherits pg_read_all_stats + pg_read_all_settings) sees full DataDir persist_path.
	out="$(psql_user monitor_user -c "SELECT persist_path FROM pgbreaker.status;")"
	assert_eq "$out" "$PRIMARY_DATA_REAL/pg_stat/pgbreaker.rules" "M9: pg_monitor sees full DataDir persist_path"

	# L7: CREATE EXTENSION works cleanly under ALTER DEFAULT PRIVILEGES REVOKE EXECUTE ON FUNCTIONS FROM PUBLIC.
	psql_su_db privdb <<'SQL'
ALTER DEFAULT PRIVILEGES REVOKE EXECUTE ON FUNCTIONS FROM PUBLIC;
CREATE EXTENSION pgbreaker;
SQL
	out="$(psql_user_db stats_user privdb -c "SELECT persist_path FROM pgbreaker.status;")"
	assert_eq "$out" "pg_stat/pgbreaker.rules" "L7: pg_read_all_stats reads status after hardened ALTER DEFAULT PRIVILEGES"
	out="$(psql_user_db stats_user privdb -c "SELECT count(*) FROM pgbreaker.rules;")"
	assert_eq "$out" "0" "L7: pg_read_all_stats reads rules after hardened ALTER DEFAULT PRIVILEGES"
	run_sql_capture "$PRIMARY_PORT" app_user privdb "SELECT * FROM pgbreaker.status;" out rc
	assert_eq "$rc" "3" "L7: app_user still denied in privdb"
	assert_contains "$out" "42501" "L7: app_user denied with 42501 in privdb"

	# Round 2 schema-hijack guard: pre-existing untrusted or non-empty pgbreaker schema must fail CREATE EXTENSION!
	psql_su_db appdb -c "CREATE SCHEMA pgbreaker AUTHORIZATION app_user;" >/dev/null
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" appdb "CREATE EXTENSION pgbreaker;" out rc
	assert_eq "$rc" "3" "schema hijack guard rejects non-superuser-owned pgbreaker schema"
	psql_su_db appdb -c "DROP SCHEMA pgbreaker;" >/dev/null

	psql_su_db appdb -c "CREATE SCHEMA pgbreaker; GRANT CREATE ON SCHEMA pgbreaker TO app_user;" >/dev/null
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" appdb "CREATE EXTENSION pgbreaker;" out rc
	assert_eq "$rc" "3" "schema hijack guard rejects non-superuser CREATE grant on pgbreaker schema"
	psql_su_db appdb -c "DROP SCHEMA pgbreaker;" >/dev/null

	psql_su_db appdb -c "CREATE SCHEMA pgbreaker; CREATE FUNCTION pgbreaker.poison() RETURNS int LANGUAGE sql AS 'SELECT 1';" >/dev/null
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" appdb "CREATE EXTENSION pgbreaker;" out rc
	assert_eq "$rc" "3" "schema hijack guard rejects pre-existing objects in pgbreaker schema"
	psql_su_db appdb -c "DROP SCHEMA pgbreaker CASCADE;" >/dev/null

	psql_su_db appdb -c "CREATE SCHEMA pgbreaker; CREATE DOMAIN pgbreaker.trip AS integer;" >/dev/null
	run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" appdb "CREATE EXTENSION pgbreaker;" out rc
	assert_eq "$rc" "3" "schema hijack guard rejects pre-existing domain/type in pgbreaker schema"
	psql_su_db appdb -c "DROP SCHEMA pgbreaker CASCADE;" >/dev/null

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
	pass_suite "Test 4: Direct ACLs (M9/L7), exemptions (superuser/SET ROLE/INHERIT FALSE/EXPLAIN/Workers>=1 & hits=1) & precedence"
}

# -------------------------------------------------------------------------
# Test 5: Deterministic Concurrency Limit (max_concurrency = 2, L19)
# -------------------------------------------------------------------------
test_05_concurrency_limit() {
	local qid rid elapsed_ms

	qid="$(get_query_id "SELECT pg_advisory_lock(900501), pg_advisory_unlock(900501)")"
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => 2);")"

	elapsed_ms="$(python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app3 = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
errs = []

try:
    app3.exec_ok("SET lock_timeout = '2s';")
    su_lock.exec_ok("SELECT pg_advisory_lock(900501);")

    def worker():
        c = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
        try:
            c.exec_ok("SELECT pg_advisory_lock(900501), pg_advisory_unlock(900501);")
        except Exception as exc:
            errs.append(str(exc))
        finally:
            c.close()

    threads = [threading.Thread(target=worker), threading.Thread(target=worker)]
    for t in threads:
        t.start()

    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};") == "2":
            break
        time.sleep(0.02)
    cur_ac = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(cur_ac == "2", f"expected active_count=2, got {cur_ac}")

    # 3rd concurrent session must fast-fail immediately with 53P01 (lock_timeout guards against hang on regression).
    t0 = time.monotonic()
    ok, _, st, _, det = app3.exec_raw("SELECT pg_advisory_lock(900501), pg_advisory_unlock(900501);")
    elapsed = int((time.monotonic() - t0) * 1000)
    chk.check(not ok, "3rd concurrent query unexpectedly succeeded")
    chk.check(st == "53P01", f"expected 53P01, got {st}")
    chk.check(f"pgbreaker rule_id={rid} reason=concurrency_limit" in det, f"unexpected detail: {det}")

    # Release barrier and confirm both holders finish cleanly.
    su_lock.exec_ok("SELECT pg_advisory_unlock(900501);")
    for t in threads:
        t.join(timeout=5.0)
        chk.check(not t.is_alive(), "worker thread timed out")
    chk.check(not errs, f"worker errors: {errs}")

    row = su_conn.scalar(f"SELECT active_count || '|' || hits_total || '|' || rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(row == "0|3|1", f"unexpected stats: {row}")
    chk.flush()
    print(elapsed)
finally:
    su_lock.close()
    app3.close()
    su_conn.close()
PY
)"
	add_py_checks
	assert_le "$elapsed_ms" "800" "3rd session fast-failed immediately (<800ms, actual=${elapsed_ms}ms)"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 5: Deterministic concurrency limit (max_concurrency=2, 3rd fast-failed in ${elapsed_ms}ms, active_count=0)"
}

# -------------------------------------------------------------------------
# Test 6: Zero-Leak Chaos (M2 same-backend nesting, pooled-conn ERROR/timeout/
#         cancel/terminate, H3/M14 live cursors, M1 ledger=32, H1/H2 stale-gen)
# -------------------------------------------------------------------------
test_06_zero_leak_chaos() {
	local rid out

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

CREATE OR REPLACE FUNCTION public.pgb_midflight_nested()
RETURNS text
LANGUAGE plpgsql
AS $$
DECLARE
	res text;
BEGIN
	PERFORM pg_advisory_lock(900201);
	PERFORM pg_advisory_unlock(900201);
	SELECT val INTO res FROM pgb_test_tbl WHERE id = 1;
	RETURN res;
END;
$$;
GRANT EXECUTE ON FUNCTION public.pgb_midflight_nested() TO PUBLIC;

CREATE OR REPLACE FUNCTION public.pgb_open_refcur(p_cur refcursor)
RETURNS refcursor
LANGUAGE plpgsql
AS $$
BEGIN
	OPEN p_cur FOR SELECT val FROM pgb_test_tbl WHERE id <= 5 ORDER BY id;
	RETURN p_cur;
END;
$$;
GRANT EXECUTE ON FUNCTION public.pgb_open_refcur(refcursor) TO PUBLIC;

CREATE OR REPLACE FUNCTION public.pgb_stable_key()
RETURNS int
LANGUAGE plpgsql
STABLE
AS $$
DECLARE
	v int;
BEGIN
	SELECT min(id) INTO v FROM pgb_test_tbl;
	RETURN v;
END;
$$;
GRANT EXECUTE ON FUNCTION public.pgb_stable_key() TO PUBLIC;
SQL

	# 6a. M2: Rule added mid-flight while outer PL/pgSQL started with 0 rules -> nested SQL stays exempt,
	#     AND post-function top-level probe on the SAME backend connection IS blocked!
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, cfile = sys.argv[2:7]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
result = []

try:
    su_lock.exec_ok("SELECT pg_advisory_lock(900201);")

    def run_fn():
        c = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
        try:
            fn_val = c.scalar("SELECT public.pgb_midflight_nested();")
            # Immediately probe top-level query on the SAME backend connection before closing!
            ok, _, st, _, _ = c.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 1;")
            result.append(("ok", fn_val, ok, st))
        except Exception as exc:
            result.append(("err", str(exc)))
        finally:
            c.close()

    t = threading.Thread(target=run_fn)
    t.start()

    deadline = time.monotonic() + 5.0
    waiting = "0"
    while time.monotonic() < deadline:
        waiting = su_conn.scalar(
            "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND objid = 900201 AND NOT granted;"
        )
        if waiting == "1":
            break
        time.sleep(0.02)
    chk.check(waiting == "1", "M2: PL/pgSQL worker never reached advisory lock wait")

    su_conn.exec_ok("SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 0);")
    su_lock.exec_ok("SELECT pg_advisory_unlock(900201);")

    t.join(timeout=5.0)
    chk.check(not t.is_alive(), "M2: PL/pgSQL worker timed out")
    chk.check(result == [("ok", "row-1", False, "53P01")],
              f"M2: unexpected mid-flight/same-backend result: {result}")
    chk.flush()
finally:
    su_lock.close()
    su_conn.close()
PY
	add_py_checks
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	# Role-scoped concurrency rule covering ALL app_user queries.
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 4);")"

	# 6b-6e: Pooled-connection zero-leak checks for divide-by-zero ERROR, statement_timeout,
	#        pg_cancel_backend() (assert active_count==0 WHILE connection remains OPEN!),
	#        and pg_terminate_backend() (assert returns 't' & target observes 57P01).
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")

def active():
    return int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};"))

try:
    # 6b. Divide-by-zero ERROR x5 on a persistent pooled connection (check active_count==0 BEFORE closing!).
    for i in range(5):
        ok, _, st, _, _ = app.exec_raw("SELECT 1 / (g - g) FROM generate_series(1, 3) AS g;")
        chk.check((not ok) and st == "22012", f"6b iter {i}: expected 22012, got ok={ok} st={st}")
        chk.check(active() == 0, f"6b iter {i}: leaked slot while connection open: {active()}")

    # 6c. statement_timeout on the same persistent pooled connection.
    app.exec_ok("SET statement_timeout = '150ms';")
    ok, _, st, _, _ = app.exec_raw("SELECT pg_sleep(5);")
    chk.check((not ok) and st == "57014", f"6c: expected 57014, got ok={ok} st={st}")
    chk.check(active() == 0, f"6c: leaked slot after statement_timeout while connection open: {active()}")
    app.exec_ok("RESET statement_timeout;")
    chk.check(app.scalar("SELECT 1;") == "1", "6c: pooled connection still usable after timeout")

    # 6d. pg_cancel_backend() on persistent connection (check active_count==0 BEFORE closing!).
    su_lock.exec_ok("SELECT pg_advisory_lock(900604);")
    cancel_res = []
    app_pid = app.scalar("SELECT pg_backend_pid();")

    def run_cancel_target():
        cancel_res.append(app.exec_raw("SELECT pg_advisory_lock(900604), pg_advisory_unlock(900604);"))

    t = threading.Thread(target=run_cancel_target)
    t.start()
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline and active() != 1:
        time.sleep(0.02)
    chk.check(active() == 1, f"6d: expected active=1 before cancel, got {active()}")

    canceled = su_conn.scalar(f"SELECT pg_cancel_backend({app_pid});")
    chk.check(canceled == "t", f"6d: pg_cancel_backend returned {canceled}")
    t.join(timeout=5.0)
    chk.check(not t.is_alive() and len(cancel_res) == 1, "6d: cancel target did not exit")
    ok, _, st, _, _ = cancel_res[0]
    chk.check((not ok) and st == "57014", f"6d: expected 57014 on cancel, got ok={ok} st={st}")
    # CRITICAL pooled-connection check: verify active_count == 0 WHILE app stays connected!
    chk.check(active() == 0, f"6d: leaked slot after cancel while connection open: {active()}")
    chk.check(app.scalar("SELECT 1;") == "1", "6d: pooled connection still usable after cancel")

    # 6e. pg_terminate_backend() -> assert returns 't', target observes 57P01, active_count returns to 0!
    term_conn = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
    term_pid = term_conn.scalar("SELECT pg_backend_pid();")
    term_res = []

    def run_term_target():
        term_res.extend(term_conn.exec_send_all("SELECT pg_advisory_lock(900604), pg_advisory_unlock(900604);"))

    t2 = threading.Thread(target=run_term_target)
    t2.start()
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline and active() != 1:
        time.sleep(0.02)
    chk.check(active() == 1, f"6e: expected active=1 before terminate, got {active()}")

    terminated = su_conn.scalar(f"SELECT pg_terminate_backend({term_pid});")
    chk.check(terminated == "t", f"6e: pg_terminate_backend returned {terminated}")
    t2.join(timeout=5.0)
    chk.check(not t2.is_alive() and len(term_res) >= 1, "6e: terminated target did not return")
    has_57p01 = any((not r[0]) and r[2] == "57P01" for r in term_res)
    chk.check(has_57p01, f"6e: expected FATAL SQLSTATE 57P01 on terminate, got {term_res}")
    term_conn.close()

    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline and active() != 0:
        time.sleep(0.02)
    chk.check(active() == 0, f"6e: leaked slot after terminate: {active()}")

    su_lock.exec_ok("SELECT pg_advisory_unlock(900604);")
    chk.flush()
finally:
    app.close()
    su_lock.close()
    su_conn.close()
PY
	add_py_checks

	# 6f. H3 & M14: Live second-session active_count assertions across savepoints, cursors,
	#     out-of-order CLOSE, WITH HOLD COMMIT, and parent cursor failing inside child savepoint!
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")

def active():
    return int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};"))

try:
    app.exec_ok("BEGIN;")
    app.exec_ok("DECLARE c1 CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;")
    app.exec_ok("FETCH 1 FROM c1;")
    chk.check(active() == 1, f"expected 1 after c1, got {active()}")

    app.exec_ok("SAVEPOINT sp1;")
    app.exec_ok("DECLARE c2 CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;")
    app.exec_ok("FETCH 1 FROM c2;")
    chk.check(active() == 2, f"expected 2 after c2, got {active()}")

    app.exec_ok("ROLLBACK TO SAVEPOINT sp1;")
    chk.check(active() == 1, f"expected 1 after ROLLBACK TO sp1, got {active()}")

    app.exec_ok("SAVEPOINT sp2;")
    app.exec_ok("DECLARE c3 CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;")
    app.exec_ok("FETCH 1 FROM c3;")
    chk.check(active() == 2, f"expected 2 after c3, got {active()}")

    app.exec_ok("RELEASE SAVEPOINT sp2;")
    chk.check(active() == 2, f"expected 2 after RELEASE sp2 (reparented), got {active()}")

    app.exec_ok("CLOSE c1;")
    chk.check(active() == 1, f"expected 1 after out-of-order CLOSE c1, got {active()}")

    app.exec_ok("CLOSE c3;")
    chk.check(active() == 0, f"expected 0 after CLOSE c3, got {active()}")
    app.exec_ok("COMMIT;")
    chk.check(active() == 0, f"expected 0 after COMMIT, got {active()}")

    # WITH HOLD cursor across COMMIT.
    app.exec_ok("BEGIN;")
    app.exec_ok("DECLARE ch CURSOR WITH HOLD FOR SELECT id FROM pgb_test_tbl LIMIT 5;")
    app.exec_ok("FETCH 1 FROM ch;")
    chk.check(active() == 1, f"expected 1 with WITH HOLD open, got {active()}")
    app.exec_ok("COMMIT;")
    chk.check(active() == 0, f"expected 0 after WITH HOLD COMMIT, got {active()}")
    app.exec_ok("FETCH 1 FROM ch;")
    app.exec_ok("CLOSE ch;")
    chk.check(active() == 0, f"expected 0 after WITH HOLD CLOSE, got {active()}")

    # H3: Parent-owned cursor fails inside child savepoint while sibling cursor stays open!
    app.exec_ok("BEGIN;")
    app.exec_ok("DECLARE c_sib CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 10;")
    app.exec_ok("FETCH 1 FROM c_sib;")
    chk.check(active() == 1, f"H3: expected 1 with c_sib, got {active()}")

    app.exec_ok("DECLARE c_bad CURSOR FOR SELECT 1 / (id - 2) FROM pgb_test_tbl WHERE id <= 3 ORDER BY id;")
    app.exec_ok("FETCH 1 FROM c_bad;")
    chk.check(active() == 2, f"H3: expected 2 with c_sib + c_bad, got {active()}")

    app.exec_ok("SAVEPOINT sp_err;")
    ok, _, st, _, _ = app.exec_raw("FETCH 1 FROM c_bad;")
    chk.check((not ok) and st == "22012", f"H3: expected 22012, got ok={ok} st={st}")
    app.exec_ok("ROLLBACK TO SAVEPOINT sp_err;")

    # CRITICAL H3 CHECK: c_bad slot MUST already be released BEFORE outer COMMIT!
    chk.check(active() == 1, f"H3 LEAK: expected active_count == 1 before outer COMMIT, got {active()}")

    app.exec_ok("CLOSE c_sib;")
    chk.check(active() == 0, f"H3: expected 0 after CLOSE c_sib, got {active()}")
    app.exec_ok("COMMIT;")
    chk.check(active() == 0, f"H3: expected 0 after outer COMMIT, got {active()}")

    # Round 2 Portal High 1: NO SCROLL parent cursor backward fetch fails before ExecutorRun ->
    # MarkPortalFailed cleanup MUST release slot immediately BEFORE ROLLBACK TO SAVEPOINT / CLOSE!
    app.exec_ok("BEGIN;")
    app.exec_ok("DECLARE c_noscroll NO SCROLL CURSOR FOR SELECT id FROM pgb_test_tbl ORDER BY id LIMIT 10;")
    app.exec_ok("FETCH 1 FROM c_noscroll;")
    chk.check(active() == 1, f"NO SCROLL: expected active=1 after forward FETCH, got {active()}")
    app.exec_ok("SAVEPOINT sp_bw;")
    ok, _, st, _, _ = app.exec_raw("FETCH BACKWARD 1 FROM c_noscroll;")
    chk.check((not ok) and st == "55000", f"NO SCROLL: expected 55000 on backward fetch, got ok={ok} st={st}")
    chk.check(active() == 0, f"NO SCROLL LEAK: expected active=0 BEFORE ROLLBACK TO SAVEPOINT/CLOSE, got {active()}")
    app.exec_ok("ROLLBACK TO SAVEPOINT sp_bw;")
    app.exec_ok("CLOSE c_noscroll;")
    app.exec_ok("COMMIT;")
    chk.check(active() == 0, f"NO SCROLL: expected 0 after COMMIT, got {active()}")
    chk.flush()
finally:
    app.close()
    su_conn.close()
PY
	add_py_checks

	# 6j. Round 2 Portal High 2 (returned refcursor) & Medium 1 (SCROLL + STABLE SPI + MOVE ABSOLUTE 0).
	local rc_qid
	rc_qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id <= 5 ORDER BY id")"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rc_qid" "$PY_CHECKS_FILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rc_qid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app1 = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
app2 = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")

try:
    # Subcase A: Returned refcursor MUST be rejected with 53P01 when inner query_id is tripped!
    su_conn.exec_ok(f"SELECT pgbreaker.trip({rc_qid});")
    app1.exec_ok("BEGIN;")
    app1.exec_ok("SELECT public.pgb_open_refcur('rc_trip');")
    ok, _, st, _, det = app1.exec_raw("FETCH 1 FROM rc_trip;")
    chk.check((not ok) and st == "53P01" and f"query_id={rc_qid}" in det,
              f"refcursor trip: expected 53P01 for qid={rc_qid}, got ok={ok} st={st} det={det}")
    app1.exec_ok("ROLLBACK;")

    # Subcase B: Returned refcursor under max_concurrency=1 charges on first FETCH and blocks 2nd session!
    rc_rid = su_conn.scalar(f"SELECT pgbreaker.set_rule(query_id => {rc_qid}, max_concurrency => 1);")
    app1.exec_ok("BEGIN;")
    app1.exec_ok("SELECT public.pgb_open_refcur('rc1');")
    v1 = app1.scalar("FETCH 1 FROM rc1;")
    chk.check(v1 == "row-1", f"refcursor FETCH 1 expected row-1, got {v1}")
    ac1 = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rc_rid};"))
    chk.check(ac1 == 1, f"refcursor expected active_count=1 after FETCH, got {ac1}")

    app2.exec_ok("BEGIN;")
    app2.exec_ok("SELECT public.pgb_open_refcur('rc2');")
    ok, _, st, _, det = app2.exec_raw("FETCH 1 FROM rc2;")
    chk.check((not ok) and st == "53P01" and "reason=concurrency_limit" in det,
              f"refcursor 2nd session expected 53P01, got ok={ok} st={st} det={det}")
    app2.exec_ok("ROLLBACK;")

    app1.exec_ok("CLOSE rc1;")
    app1.exec_ok("COMMIT;")
    ac0 = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rc_rid};"))
    chk.check(ac0 == 0, f"refcursor expected active_count=0 after CLOSE/COMMIT, got {ac0}")

    # Subcase C (Medium 1): SCROLL cursor + STABLE SPI SQL + MOVE ABSOLUTE 0 under max_concurrency=1!
    su_conn.exec_ok("SELECT pgbreaker.clear_rules();")
    scr_rid = su_conn.scalar("SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 1);")
    app1.exec_ok("BEGIN;")
    app1.exec_ok("DECLARE c_scr SCROLL CURSOR FOR SELECT val FROM pgb_test_tbl WHERE id = public.pgb_stable_key();")
    r1 = app1.scalar("FETCH 1 FROM c_scr;")
    chk.check(r1 == "row-1", f"SCROLL cursor first FETCH expected row-1, got {r1}")
    ac_scr = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {scr_rid};"))
    chk.check(ac_scr == 1, f"SCROLL cursor expected active_count=1, got {ac_scr}")

    # MOVE ABSOLUTE 0 invokes ExecutorRewind -> ExecReScan -> STABLE SPI SQL; must NOT self-lock!
    app1.exec_ok("MOVE ABSOLUTE 0 IN c_scr;")
    r2 = app1.scalar("FETCH 1 FROM c_scr;")
    chk.check(r2 == "row-1", f"SCROLL cursor post-rewind FETCH expected row-1, got {r2}")
    app1.exec_ok("CLOSE c_scr;")
    app1.exec_ok("COMMIT;")
    ac_end = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {scr_rid};"))
    chk.check(ac_end == 0, f"SCROLL cursor expected active_count=0 after CLOSE, got {ac_end}")
    chk.flush()
finally:
    app2.close()
    app1.close()
    su_conn.close()
PY
	add_py_checks

	# Restore role-scoped rule for 6g/6h/6i below.
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 4);")"

	# 6g. M1: 32 open concurrency cursors fill ledger -> 33rd enforced concurrency query rejected with 53P01!
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 50);" >/dev/null
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")

try:
    app.exec_ok("BEGIN;")
    for i in range(1, 33):
        app.exec_ok(f"DECLARE c_led_{i} CURSOR FOR SELECT id FROM pgb_test_tbl LIMIT 2;")
        app.exec_ok(f"FETCH 1 FROM c_led_{i};")

    ac = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};"))
    chk.check(ac == 32, f"M1: expected 32 active cursors, got {ac}")

    ok, _, st, _, det = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 1;")
    chk.check((not ok) and st == "53P01" and "reason=concurrency_limit" in det,
              f"M1: 33rd query should reject with 53P01, got ok={ok} st={st} det={det}")

    app.exec_ok("ROLLBACK;")
    ac_after = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};"))
    chk.check(ac_after == 0, f"M1: leaked slots after ROLLBACK: {ac_after}")
    chk.flush()
finally:
    app.close()
    su_conn.close()
PY
	add_py_checks

	# 6h. PL/pgSQL deep recursion + internal EXCEPTION under max_concurrency=1 (no self-lock!).
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 1);" >/dev/null
	out="$(psql_user app_user -c "SELECT public.pgb_chaos_recurse(6);")"
	assert_eq "$out" "27" "PL/pgSQL nested recursion (depth 6) + EXCEPTION succeeded under max_concurrency=1"
	assert_all_active_zero "chaos 6h (PL/pgSQL nested recursion)"

	# 6i. H1/H2: Mid-flight remove_rule + replacement WITH a live replacement holder ->
	#     old stale-gen release MUST NOT decrement replacement rule's active_count!
	psql_su -c "SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 2);" >/dev/null
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$rid" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, rid, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
errs = []

try:
    su_lock.exec_ok("SELECT pg_advisory_lock(900601);")
    su_lock.exec_ok("SELECT pg_advisory_lock(900602);")

    def holder(key):
        c = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
        try:
            c.exec_ok(f"SELECT pg_advisory_lock({key}), pg_advisory_unlock({key});")
        except Exception as exc:
            errs.append(f"key={key}: {exc}")
        finally:
            c.close()

    t_old = threading.Thread(target=holder, args=(900601,))
    t_old.start()

    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};") == "1":
            break
        time.sleep(0.02)
    chk.check(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};") == "1",
              "old holder failed to acquire slot")

    # Remove old rule mid-flight and allocate replacement rule.
    removed = su_conn.scalar(f"SELECT pgbreaker.remove_rule({rid});")
    chk.check(removed == "t", f"remove_rule({rid}) returned {removed}")
    new_rid = su_conn.scalar("SELECT pgbreaker.set_rule(query_id => 0, role_name => 'app_user', max_concurrency => 2);")

    # Start a live holder under the replacement rule BEFORE releasing the old holder!
    t_new = threading.Thread(target=holder, args=(900602,))
    t_new.start()
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {new_rid};") == "1":
            break
        time.sleep(0.02)
    chk.check(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {new_rid};") == "1",
              "replacement holder failed to acquire slot")

    # Release old holder -> stale-gen release MUST leave replacement active_count == 1!
    su_lock.exec_ok("SELECT pg_advisory_unlock(900601);")
    t_old.join(timeout=5.0)
    chk.check(not t_old.is_alive(), "old holder timed out")
    still_one = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {new_rid};")
    chk.check(still_one == "1", f"stale-gen release corrupted live replacement active_count: {still_one}")

    # Release replacement holder -> active_count drops cleanly to 0!
    su_lock.exec_ok("SELECT pg_advisory_unlock(900602);")
    t_new.join(timeout=5.0)
    chk.check((not t_new.is_alive()) and (not errs), f"holder errors: {errs}")
    final_ac = su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {new_rid};")
    chk.check(final_ac == "0", f"replacement active_count expected 0, got {final_ac}")
    chk.flush()
finally:
    su_lock.close()
    su_conn.close()
PY
	add_py_checks

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 6: Zero-leak chaos (M2 same-backend, pooled ERROR/timeout/cancel/term, H3/M14 cursors, M1 ledger=32, stale-gen live holder)"
}

# -------------------------------------------------------------------------
# Test 7: Extended Query Protocol (PQexecParams PG 14-18, L17) & PREPARE
# -------------------------------------------------------------------------
test_07_extended_query_and_prepare() {
	local qid out rc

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

	# 7b. L17: True wire-level Extended Query Protocol via libpq PQexecParams (works across ALL PG 14-18!).
	python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$qid" "$PY_CHECKS_FILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, qid, cfile = sys.argv[2:7]
chk = Checker(cfile)
lib = load_libpq(libdir)
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
try:
    ok, _, st, msg, det = app.exec_params_raw(
        "SELECT count(*) FROM pgb_test_tbl WHERE id = $1",
        ["42"],
    )
    chk.check(not ok, "PQexecParams unexpectedly succeeded on tripped query")
    chk.check(st == "53P01", f"expected 53P01, got {st} ({msg})")
    chk.check(f"query_id={qid}" in det, f"unexpected PQexecParams detail: {det}")
    chk.flush()
finally:
    app.close()
PY
	add_py_checks

	# 7c. Also verify psql \bind on PG 16+.
	if [ "$PG_MAJOR" -ge 16 ]; then
		set +e
		out="$("$PGBIN/psql" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user -d postgres -X -v ON_ERROR_STOP=1 2>&1 <<'EOF'
\set VERBOSITY verbose
SELECT count(*) FROM pgb_test_tbl WHERE id = $1 \bind 42 \g
EOF
)"
		rc=$?
		set -e
		assert_eq "$rc" "3" "psql \\bind Extended Query Protocol rejected"
		assert_contains "$out" "53P01" "psql \\bind SQLSTATE 53P01"
	fi

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 7: Extended Query Protocol (libpq PQexecParams PG 14-18) & PREPARE/EXECUTE cached generic plan interception"
}

# -------------------------------------------------------------------------
# Test 8: GCRA QPS Rate Limit (Full Accounting + Elapsed Bounds + M15)
# -------------------------------------------------------------------------
test_08_gcra_qps() {
	local qid rid summary

	qid="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 3")"
	rid="$(psql_su -c "SELECT pgbreaker.set_rule(query_id => $qid, max_concurrency => -1, max_qps => 5, burst => 3);")"

	summary="$(python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$qid" "$rid" "$PY_CHECKS_FILE" <<'PY'
import math, sys, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, qid, rid, cfile = sys.argv[2:9]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")

try:
    # Phase 1: Pure QPS rule (5 QPS, burst=3) -> 12 rapid queries, full accounting & elapsed bound.
    ok1 = 0
    rej1 = 0
    t0 = time.monotonic()
    for i in range(12):
        ok, rows, st, msg, det = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 3;")
        if ok:
            chk.check(rows == [["row-3"]], f"phase1 iter {i}: unexpected rows {rows}")
            ok1 += 1
        else:
            chk.check(st == "53P01" and "reason=qps_limit" in det,
                      f"phase1 iter {i}: expected 53P01/qps_limit, got st={st} msg={msg} det={det}")
            rej1 += 1
    elapsed1 = time.monotonic() - t0
    max_ok1 = 3 + math.ceil(elapsed1 * 5.0)
    chk.check(ok1 + rej1 == 12, f"phase1 accounting mismatch: ok={ok1} rej={rej1}")
    chk.check(ok1 >= 3, f"phase1 allowed < burst (ok={ok1})")
    chk.check(ok1 <= max_ok1, f"phase1 exceeded elapsed GCRA bound (ok={ok1}, max={max_ok1}, elapsed={elapsed1:.3f}s)")
    chk.check(rej1 >= 7, f"phase1 rejected too few (rej={rej1})")

    # Replenish tokens and verify recovery.
    time.sleep(0.7)
    chk.check(app.scalar("SELECT val FROM pgb_test_tbl WHERE id = 3;") == "row-3",
              "phase1 recovery after replenishment failed")

    # Phase 2 (M15): Combined concurrency=2 + QPS=5 + burst=2; reset_stats() first and check exact delta!
    su_conn.exec_ok(f"SELECT pgbreaker.set_rule(query_id => {qid}, max_concurrency => 2, max_qps => 5, burst => 2);")
    su_conn.exec_ok("SELECT pgbreaker.reset_stats();")
    post_reset = su_conn.scalar(f"SELECT hits_total || '|' || rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};")
    chk.check(post_reset == "0|0", f"M15: stats not zero right after reset_stats(): {post_reset}")
    time.sleep(0.6)

    ok2 = 0
    rej2 = 0
    t0 = time.monotonic()
    for i in range(8):
        ok, rows, st, msg, det = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 3;")
        if ok:
            chk.check(rows == [["row-3"]], f"phase2 iter {i}: unexpected rows {rows}")
            ok2 += 1
        else:
            chk.check(st == "53P01" and "reason=qps_limit" in det,
                      f"phase2 iter {i}: expected 53P01/qps_limit, got st={st} msg={msg} det={det}")
            rej2 += 1
    elapsed2 = time.monotonic() - t0
    max_ok2 = 2 + math.ceil(elapsed2 * 5.0)
    chk.check(ok2 + rej2 == 8, f"phase2 accounting mismatch: ok={ok2} rej={rej2}")
    chk.check(ok2 >= 2, f"M15: phase2 burst admissions < 2 (ok2={ok2})")
    chk.check(ok2 <= max_ok2, f"M15: phase2 exceeded elapsed GCRA bound (ok2={ok2}, max={max_ok2}, elapsed={elapsed2:.3f}s)")
    chk.check(rej2 >= 4, f"M15: phase2 QPS rejections < 4 (rej2={rej2})")

    # Verify active_count == 0 and exact rejects_total delta BEFORE closing app connection!
    ac2 = int(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {rid};"))
    rej_stat = int(su_conn.scalar(f"SELECT rejects_total FROM pgbreaker.rules WHERE rule_id = {rid};"))
    chk.check(ac2 == 0, f"M15: active_count leaked while connection open: {ac2}")
    chk.check(rej_stat == rej2, f"M15: rejects_total ({rej_stat}) != observed QPS rejects ({rej2})")
    chk.flush()
    print(f"p1_ok={ok1} p1_rej={rej1} p2_ok={ok2} p2_rej={rej2}")
finally:
    app.close()
    su_conn.close()
PY
)"
	add_py_checks

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 8: GCRA QPS rate limit ($summary, exact deltas & elapsed bounds, active_count=0)"
}

# -------------------------------------------------------------------------
# Test 9: Durability (H4 crash retry), Fail-Open (M4 FIFO / CRC / truncated),
#         Lowered max_rules (M5), Crash-Restart & Concurrent Mutators (L20)
# -------------------------------------------------------------------------
test_09_persistence_and_fail_open() {
	local q1 q2 q3 q_crash before_rules after_rules persist_file log_before new_logs out rc
	local sha_before sha_after i pid sql

	persist_file="$PRIMARY_DATA/pg_stat/pgbreaker.rules"
	q1="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 101")"
	q2="$(get_query_id "SELECT count(*) FROM pgb_test_tbl WHERE id > 102")"
	q3="$(get_query_id "SELECT max(id) FROM pgb_test_tbl WHERE id < 103")"
	q_crash="$(get_query_id "SELECT min(id) FROM pgb_test_tbl WHERE id > 104")"

	psql_su -c "SELECT pgbreaker.trip($q1);" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q2, db_name => 'postgres', role_name => 'app_user', max_concurrency => 3);" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q3, max_qps => 20, burst => 5, shadow => true);" >/dev/null
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "3|t" "3 persisted rules created"

	if [ ! -s "$persist_file" ]; then
		fail "Persistence file '$persist_file' missing or empty"
	fi
	before_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"

	# 9a. Clean restart restores all 3 rules verbatim.
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w restart >/dev/null
	after_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"
	assert_eq "$after_rules" "$before_rules" "all 3 rules preserved identically across pg_ctl restart"
	assert_eq "$(psql_su -c "SELECT persisted FROM pgbreaker.status;")" "t" "persisted=t after clean restart"
	assert_all_active_zero "post-restart active_count"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 101;" out rc
	assert_eq "$rc" "3" "persisted trip rule enforces immediately after restart"
	assert_contains "$out" "53P01" "post-restart rejection SQLSTATE 53P01"

	# 9b. L20: Mutate a distinguishable new rule immediately before immediate crash-restart (-m immediate)!
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q_crash, max_concurrency => 7);" >/dev/null
	before_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -m immediate stop >/dev/null
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	after_rules="$(psql_su -c "SELECT rule_id, query_id, db_oid, role_oid, max_concurrency, max_qps, burst, shadow FROM pgbreaker.rules ORDER BY rule_id;")"
	assert_eq "$after_rules" "$before_rules" "L20: newly mutated rule + all prior rules survive immediate crash-restart"

	# 9c. H4: Unwritable pg_stat -> in-memory rule applies + WARNING + persisted=f ->
	#     restore perms + retry -> persisted=t -> crash-restart proves retried rule is durable!
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	chmod 500 "$PRIMARY_DATA/pg_stat"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	psql_su -c "SELECT pgbreaker.trip($q1);" >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "H4: unwritable pg_stat emits WARNING"
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "1|f" "H4: persisted=f when disk save failed"

	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 101;" out rc
	assert_eq "$rc" "3" "H4: in-memory emergency trip enforces even when disk save failed"
	assert_contains "$out" "53P01" "H4: in-memory enforcement SQLSTATE 53P01"

	chmod 700 "$PRIMARY_DATA/pg_stat"
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q1, max_concurrency => 0);" >/dev/null
	assert_eq "$(psql_su -c "SELECT persisted FROM pgbreaker.status;")" "t" "H4: retry flush restored persisted=t"

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -m immediate stop >/dev/null
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "1|t" "H4: retried rule persisted across crash-restart"
	run_sql_capture "$PRIMARY_PORT" app_user postgres "SELECT val FROM pgb_test_tbl WHERE id = 101;" out rc
	assert_eq "$rc" "3" "H4: retried rule enforces after crash-restart"
	assert_contains "$out" "53P01" "H4: post-crash enforcement SQLSTATE 53P01"

	# 9d. M5: Lowered pgbreaker.max_rules preserves oversized file on disk until clear_rules().
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	psql_su >/dev/null <<'SQL'
SELECT pgbreaker.set_rule(query_id => (500000 + g)::bigint, max_concurrency => 5)
FROM generate_series(1, 20) AS g;
SQL
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "20|t" "M5: 20 rules persisted"
	sha_before="$(python3 -E -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$persist_file")"

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "pgbreaker.max_rules" "16"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "M5: lowered max_rules emits WARNING on startup"
	assert_eq "$(psql_su -c "SELECT rule_count, max_rules, persisted FROM pgbreaker.status;")" "16|16|f" "M5: loaded 16/20 rules with persisted=f"

	log_before="$(wc -l < "$PRIMARY_LOG")"
	psql_su -c "SELECT pgbreaker.remove_rule((SELECT min(rule_id) FROM pgbreaker.rules));" >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "M5: mutation while persist_truncated=true emits WARNING"
	sha_after="$(python3 -E -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$persist_file")"
	assert_eq "$sha_after" "$sha_before" "M5: oversized rules file preserved untouched while persist_truncated=true"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "0|t" "M5: clear_rules() resumes persistence (persisted=t)"

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "pgbreaker.max_rules" "1024"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	# 9e. L20: Concurrent mutators convergence verified across immediate crash-restart (-m immediate).
	local pids=()
	for i in 1 2 3 4; do
		psql_su >/dev/null <<SQL &
SELECT pgbreaker.set_rule(query_id => ($((700000 + i * 100)) + g)::bigint, max_concurrency => $i)
FROM generate_series(1, 10) AS g;
SQL
		pids+=($!)
	done
	for pid in "${pids[@]}"; do
		wait "$pid" || fail "L20: concurrent mutator session failed"
	done
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "40|t" "L20: 4 concurrent mutators converged with persisted=t"
	before_rules="$(psql_su -c "SELECT rule_id, query_id, max_concurrency FROM pgbreaker.rules ORDER BY rule_id;")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -m immediate stop >/dev/null
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	after_rules="$(psql_su -c "SELECT rule_id, query_id, max_concurrency FROM pgbreaker.rules ORDER BY rule_id;")"
	assert_eq "$after_rules" "$before_rules" "L20: persisted disk image matches final shmem state after concurrent mutations + immediate crash"

	# 9f. Corrupt-File Fail-Open (CRC32C mismatch + truncated header + M4 FIFO non-blocking!).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	python3 -E -c '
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
	assert_contains "$new_logs" "CRC32C checksum mismatch" "CRC-corrupt file logs CRC reason"
	assert_eq "$(psql_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "0|f" "CRC-corrupt file fails open with 0 rules and persisted=f"
	# Round 3 High 1: no-op remove_rule() after fail-open MUST NOT overwrite corrupt file on disk!
	sha_before="$(python3 -E -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$persist_file")"
	assert_eq "$(psql_su -c "SELECT pgbreaker.remove_rule(999999);")" "f" "no-op remove_rule returns f after fail-open"
	sha_after="$(python3 -E -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$persist_file")"
	assert_eq "$sha_after" "$sha_before" "Round 3 High 1: no-op remove_rule preserved corrupt disk file untouched"
	assert_eq "$(psql_su -c "SELECT persisted FROM pgbreaker.status;")" "f" "Round 3 High 1: persisted stays f after no-op remove_rule"

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	printf 'BAD!!' > "$persist_file"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "truncated file emits WARNING"
	assert_contains "$new_logs" "truncated header" "truncated file logs header reason"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "truncated file fails open with 0 rules"

	# M4: FIFO at pgbreaker.rules must NOT hang startup (O_NONBLOCK) and must Fail-Open!
	# Round 2: Subsequent clear_rules() must replace the FIFO atomically via rename() without EINVAL!
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	rm -f "$persist_file"
	mkfifo "$persist_file"
	log_before="$(wc -l < "$PRIMARY_LOG")"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w -t 10 start >/dev/null
	new_logs="$(tail -n +"$((log_before + 1))" "$PRIMARY_LOG")"
	assert_contains "$new_logs" "WARNING:" "M4: FIFO at pgbreaker.rules emits WARNING without hanging"
	assert_contains "$new_logs" "not a regular file" "M4: FIFO logs not a regular file"
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "0" "M4: FIFO fails open with 0 rules"
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	assert_eq "$(psql_su -c "SELECT persisted FROM pgbreaker.status;")" "t" "Round 2: clear_rules() atomically replaced FIFO (persisted=t)"
	if [ ! -f "$persist_file" ] || [ -p "$persist_file" ]; then
		fail "Round 2: expected regular file after replacing FIFO at $persist_file"
	fi
	ASSERT_COUNT=$((ASSERT_COUNT + 1))

	# Round 2 L2: Startup automatically unlinks orphan pgbreaker.rules.tmp.<pid>.<seq> files ONLY!
	local orphan_tmp="$PRIMARY_DATA/pg_stat/pgbreaker.rules.tmp.99999.1"
	local keep_tmp="$PRIMARY_DATA/pg_stat/pgbreaker.rules.tmp.keepme"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	printf 'orphan' > "$orphan_tmp"
	printf 'keep' > "$keep_tmp"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null
	if [ -e "$orphan_tmp" ]; then
		fail "Round 2 L2: startup did not clean orphan temp file $orphan_tmp"
	fi
	if [ ! -f "$keep_tmp" ]; then
		fail "Round 2 L2: startup wrongly removed non-matching file $keep_tmp"
	fi
	ASSERT_COUNT=$((ASSERT_COUNT + 2))
	rm -f "$keep_tmp"

	# 9g. Un-preloaded safety check (SQLSTATE 55000 on functions, non-STRICT NULL calls, AND views).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "''"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	for sql in \
		"SELECT pgbreaker.trip(12345);" \
		"SELECT pgbreaker.trip(NULL);" \
		"SELECT pgbreaker.remove_rule(NULL);" \
		"SELECT * FROM pgbreaker.rules;" \
		"SELECT * FROM pgbreaker.status;"
	do
		run_sql_capture "$PRIMARY_PORT" "$SUPERUSER" postgres "$sql" out rc
		assert_eq "$rc" "3" "un-preloaded call fails cleanly: $sql"
		assert_contains "$out" "55000" "un-preloaded SQLSTATE 55000: $sql"
	done

	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "'pgbreaker'"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	pass_suite "Test 9: Persistence (H4 crash-verified retry, M4 FIFO, M5 max_rules truncation, L20 immediate crash & concurrent convergence, 55000 guard)"
}

# -------------------------------------------------------------------------
# Test 10: Read-Only Hot Standby (Unix-socket streaming, live WAL, seed identity)
# -------------------------------------------------------------------------
test_10_standby_local_trip() {
	if [ ! -x "$PGBIN/pg_basebackup" ]; then
		echo "  [SKIP] Test 10: pg_basebackup not available"
		return 0
	fi

	local q_seed q_local seed_row standby_seed out rc deadline repl_row marker

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	q_seed="$(get_query_id "SELECT val FROM pgb_test_tbl WHERE id = 200")"
	q_local="$(get_query_id "SELECT count(*) FROM pgb_test_tbl WHERE id > 200")"

	# L20: Seed primary with 1 active rule BEFORE pg_basebackup and record its exact identity.
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $q_seed, max_concurrency => 5);" >/dev/null
	seed_row="$(psql_su -c "SELECT rule_id, query_id, max_concurrency FROM pgbreaker.rules ORDER BY rule_id;")"

	# H6: Unix-socket replication only (-h "$SOCK_DIR", zero TCP).
	"$PGBIN/pg_basebackup" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" \
		-D "$STANDBY_DATA" -R -X stream --checkpoint=fast >/dev/null 2>&1

	cat >> "$STANDBY_DATA/postgresql.conf" <<EOF
listen_addresses = ''
port = $STANDBY_PORT
unix_socket_directories = '$SOCK_DIR'
hot_standby = on
shared_preload_libraries = 'pgbreaker'
logging_collector = off
EOF

	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -l "$STANDBY_LOG" -w start >/dev/null

	assert_eq "$(psql_standby_su -c "SELECT inet_server_addr() IS NULL;")" "t" "H6: standby connected over Unix socket"
	assert_eq "$(psql_standby_su -c "SELECT pg_is_in_recovery();")" "t" "standby is in read-only hot standby recovery"
	assert_eq "$(psql_standby_su -c "SHOW compute_query_id;")" "auto" "M12: standby runs with default compute_query_id='auto'"

	# Verify exact seed rule identity on standby before any local changes.
	standby_seed="$(psql_standby_su -c "SELECT rule_id, query_id, max_concurrency FROM pgbreaker.rules ORDER BY rule_id;")"
	assert_eq "$standby_seed" "$seed_row" "L20: standby seed rule identity matches primary verbatim"

	# Prove live Unix-socket WAL streaming from primary to standby!
	psql_su -c "INSERT INTO pgb_test_tbl (id, val) VALUES (999999, 'wal-live-marker');" >/dev/null
	deadline=$(( $(now_ms) + 5000 ))
	marker=""
	while [ "$(now_ms)" -lt "$deadline" ]; do
		marker="$(PGOPTIONS="-c statement_timeout=2000" psql_standby_su -c "SELECT COALESCE((SELECT val FROM pgb_test_tbl WHERE id = 999999), '');")"
		if [ "$marker" = "wal-live-marker" ]; then
			break
		fi
		sleep 0.05
	done
	assert_eq "$marker" "wal-live-marker" "live WAL marker row replicated from primary to standby"
	repl_row="$(psql_su -c "SELECT count(*) >= 1, COALESCE(bool_and(client_addr IS NULL), false) FROM pg_stat_replication;")"
	assert_eq "$repl_row" "t|t" "primary pg_stat_replication confirms live Unix-socket replication (client_addr IS NULL)"

	# Standby allows q_local before local trip.
	assert_ge "$(psql_standby_user app_user -c "SELECT count(*) FROM pgb_test_tbl WHERE id > 200;")" "1" "standby allows q_local before trip"

	# Trip q_local directly on the READ-ONLY STANDBY!
	out="$(psql_standby_su -c "SELECT pgbreaker.trip($q_local);")"
	assert_ge "$out" "2" "pgbreaker.trip() succeeded directly on read-only hot standby"

	run_sql_capture "$STANDBY_PORT" app_user postgres "SELECT count(*) FROM pgb_test_tbl WHERE id > 200;" out rc
	assert_eq "$rc" "3" "standby rejects tripped query for non-superuser"
	assert_contains "$out" "53P01" "standby rejection SQLSTATE 53P01"

	# Primary remains untouched (1 rule only, allows q_local).
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "1" "primary remains isolated (1 rule only)"
	assert_ge "$(psql_user app_user -c "SELECT count(*) FROM pgb_test_tbl WHERE id > 200;")" "1" "primary still executes q_local normally"

	# Standby restart restores both local rules cleanly and preserves exact seed rule identity.
	if [ ! -s "$STANDBY_DATA/pg_stat/pgbreaker.rules" ]; then
		fail "standby local persistence file missing"
	fi
	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -l "$STANDBY_LOG" -w restart >/dev/null
	assert_eq "$(psql_standby_su -c "SELECT rule_count, persisted FROM pgbreaker.status;")" "2|t" "standby restored both local rules across restart"
	standby_seed="$(psql_standby_su -c "SELECT rule_id, query_id, max_concurrency FROM pgbreaker.rules WHERE query_id = $q_seed;")"
	assert_eq "$standby_seed" "$seed_row" "L20: standby seed rule identity preserved after standby restart"
	run_sql_capture "$STANDBY_PORT" app_user postgres "SELECT count(*) FROM pgb_test_tbl WHERE id > 200;" out rc
	assert_eq "$rc" "3" "standby still enforces tripped rule after restart"
	assert_contains "$out" "53P01" "standby post-restart SQLSTATE 53P01"

	"$PGBIN/pg_ctl" -D "$STANDBY_DATA" -w stop >/dev/null
	psql_su -c "DELETE FROM pgb_test_tbl WHERE id = 999999; SELECT pgbreaker.clear_rules();" >/dev/null
	pass_suite "Test 10: Read-only hot standby (H6 socket-only WAL streaming, L20 seed identity, local trip() & standby restart)"
}

# -------------------------------------------------------------------------
# Test 11: pg_stat_statements Co-Loading (Both shared_preload_libraries Orders)
# -------------------------------------------------------------------------
test_11_pg_stat_statements_coload() {
	if [ ! -f "$SHAREDIR/extension/pg_stat_statements.control" ]; then
		fail "Test 11: pg_stat_statements extension not found in $SHAREDIR/extension"
	fi

	local order
	for order in "pg_stat_statements,pgbreaker" "pgbreaker,pg_stat_statements"; do
		"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
		set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "'$order'"
		"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

		assert_eq "$(psql_su -c "SHOW shared_preload_libraries;")" "$order" "co-load order active: $order"
		assert_eq "$(psql_su -c "SHOW compute_query_id;")" "auto" "co-load runs with default compute_query_id='auto' ($order)"

		psql_su -c "CREATE EXTENSION IF NOT EXISTS pg_stat_statements;" >/dev/null
		psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
		psql_su -c "SELECT pg_stat_statements_reset();" >/dev/null

		python3 -E - "$TMPDIR_ROOT" "$PGLIBDIR" "$SOCK_DIR" "$PRIMARY_PORT" "$SUPERUSER" "$order" "$PY_CHECKS_FILE" <<'PY'
import sys, threading, time
sys.path.insert(0, sys.argv[1])
from pgb_libpq import load_libpq, PgConn, Checker

libdir, sock, port, su, order, cfile = sys.argv[2:8]
chk = Checker(cfile)
lib = load_libpq(libdir)
su_conn = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
su_lock = PgConn(lib, f"host={sock} port={port} user={su} dbname=postgres")
app = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
app_probe = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
errs = []

try:
    app_probe.exec_ok("SET lock_timeout = '2s';")

    # 1. Execute two distinct queries as app_user so pg_stat_statements records their exact queryids.
    v = app.scalar("SELECT val FROM pgb_test_tbl WHERE id = 301;")
    chk.check(v == "row-301", f"[{order}] warmup SELECT expected row-301, got {v}")
    app.exec_ok("SELECT pg_advisory_lock(901101), pg_advisory_unlock(901101);")

    # 2. Read queryids directly from pg_stat_statements (never EXPLAIN) and verify initial calls == 1.
    trip_qid = su_conn.scalar(
        "SELECT queryid FROM pg_stat_statements "
        "WHERE userid = (SELECT oid FROM pg_roles WHERE rolname = 'app_user') "
        "  AND dbid = (SELECT oid FROM pg_database WHERE datname = 'postgres') "
        "  AND query LIKE 'SELECT val FROM pgb_test_tbl WHERE id = %' "
        "  AND calls = 1 "
        "LIMIT 1;"
    )
    chk.check(trip_qid is not None and trip_qid != "0", f"[{order}] could not read trip queryid from pg_stat_statements")

    lock_qid = su_conn.scalar(
        "SELECT queryid FROM pg_stat_statements "
        "WHERE userid = (SELECT oid FROM pg_roles WHERE rolname = 'app_user') "
        "  AND dbid = (SELECT oid FROM pg_database WHERE datname = 'postgres') "
        "  AND query LIKE 'SELECT pg_advisory_lock(%pg_advisory_unlock(%' "
        "  AND calls = 1 "
        "LIMIT 1;"
    )
    chk.check(lock_qid is not None and lock_qid != "0", f"[{order}] could not read lock queryid from pg_stat_statements")

    # 3. Concurrency cap (max_concurrency=1) keyed by pg_stat_statements.queryid!
    conc_rid = su_conn.scalar(f"SELECT pgbreaker.set_rule(query_id => {lock_qid}, max_concurrency => 1);")
    su_lock.exec_ok("SELECT pg_advisory_lock(901101);")

    def holder():
        c = PgConn(lib, f"host={sock} port={port} user=app_user dbname=postgres")
        try:
            c.exec_ok("SELECT pg_advisory_lock(901101), pg_advisory_unlock(901101);")
        except Exception as exc:
            errs.append(str(exc))
        finally:
            c.close()

    t = threading.Thread(target=holder)
    t.start()

    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {conc_rid};") == "1":
            break
        time.sleep(0.02)
    chk.check(su_conn.scalar(f"SELECT active_count FROM pgbreaker.rules WHERE rule_id = {conc_rid};") == "1",
              f"[{order}] holder failed to reach active_count=1")

    # 2nd concurrent session must fast-fail with 53P01!
    ok, _, st, _, det = app_probe.exec_raw("SELECT pg_advisory_lock(901101), pg_advisory_unlock(901101);")
    chk.check((not ok) and st == "53P01" and "reason=concurrency_limit" in det,
              f"[{order}] 2nd concurrent session not rejected: ok={ok} st={st} det={det}")

    # Release barrier and confirm clean zero-leak release + pg_stat_statements recorded completed call!
    su_lock.exec_ok("SELECT pg_advisory_unlock(901101);")
    t.join(timeout=5.0)
    chk.check((not t.is_alive()) and (not errs), f"[{order}] holder errors: {errs}")

    conc_stats = su_conn.scalar(
        f"SELECT active_count || '|' || hits_total || '|' || rejects_total "
        f"FROM pgbreaker.rules WHERE rule_id = {conc_rid};"
    )
    chk.check(conc_stats == "0|2|1", f"[{order}] unexpected concurrency stats: {conc_stats}")

    lock_calls = su_conn.scalar(
        f"SELECT calls FROM pg_stat_statements "
        f"WHERE userid = (SELECT oid FROM pg_roles WHERE rolname = 'app_user') "
        f"  AND dbid = (SELECT oid FROM pg_database WHERE datname = 'postgres') "
        f"  AND queryid = {lock_qid};"
    )
    chk.check(lock_calls == "2", f"[{order}] pg_stat_statements lock calls expected 2, got {lock_calls}")

    # 4. Trip enforcement keyed directly by pg_stat_statements.queryid!
    trip_rid = su_conn.scalar(f"SELECT pgbreaker.trip(query_id => {trip_qid});")
    ok, _, st, _, det = app.exec_raw("SELECT val FROM pgb_test_tbl WHERE id = 301;")
    chk.check((not ok) and st == "53P01" and f"rule_id={trip_rid}" in det and f"query_id={trip_qid}" in det,
              f"[{order}] tripped query not rejected with 53P01: ok={ok} st={st} det={det}")

    # 5. Un-tripped queries MUST still execute and be accurately recorded by pg_stat_statements!
    c1 = app.scalar("SELECT count(*) FROM pgb_test_tbl WHERE id <= 301;")
    c2 = app.scalar("SELECT count(*) FROM pgb_test_tbl WHERE id <= 301;")
    chk.check(c1 == "301" and c2 == "301", f"[{order}] un-tripped SELECT count(*) failed: {c1}, {c2}")

    untr_calls = su_conn.scalar(
        "SELECT calls FROM pg_stat_statements "
        "WHERE userid = (SELECT oid FROM pg_roles WHERE rolname = 'app_user') "
        "  AND dbid = (SELECT oid FROM pg_database WHERE datname = 'postgres') "
        "  AND query LIKE 'SELECT count(*) FROM pgb_test_tbl WHERE id <= %' "
        "LIMIT 1;"
    )
    chk.check(untr_calls == "2", f"[{order}] pg_stat_statements un-tripped calls expected 2, got {untr_calls}")

    # Verify zero active_count leaks across all rules before teardown.
    total_active = su_conn.scalar("SELECT COALESCE(SUM(active_count), 0) FROM pgbreaker.rules;")
    chk.check(total_active == "0", f"[{order}] leaked active_count: {total_active}")
    chk.flush()
finally:
    app_probe.close()
    app.close()
    su_lock.close()
    su_conn.close()
PY
		add_py_checks
		psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	done

	# Restore clean single-extension shared_preload_libraries='pgbreaker'.
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "'pgbreaker'"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	pass_suite "Test 11: pg_stat_statements co-loading (both preload orders: queryid parity, concurrency/trip enforcement, stats recording, 0 leaks)"
}

# -------------------------------------------------------------------------
# Test 12: pgbench Micro-Benchmark (Explicit Exit Checks & -n)
# -------------------------------------------------------------------------
BENCH_TPS=""
BENCH_LAT=""

run_pgbench_case() {
	local label="$1"
	local reset_after_warm="${2:-0}"
	local warm_out="$TMPDIR_ROOT/pgbench_warm.out"
	local meas_out="$TMPDIR_ROOT/pgbench_meas.out"
	local rc=0

	set +e
	"$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user \
		-n -S -M prepared -c "$BENCH_CLIENTS" -j "$BENCH_THREADS" -T "$BENCH_WARMUP" \
		benchdb >"$warm_out" 2>&1
	rc=$?
	set -e
	if [ "$rc" -ne 0 ]; then
		fail "pgbench warmup failed for '$label' (rc=$rc): $(cat "$warm_out")"
	fi

	if [ "$reset_after_warm" = "1" ]; then
		psql_su -c "SELECT pgbreaker.reset_stats();" >/dev/null
	fi

	set +e
	"$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U app_user \
		-n -S -M prepared -c "$BENCH_CLIENTS" -j "$BENCH_THREADS" -T "$BENCH_SECONDS" \
		benchdb >"$meas_out" 2>&1
	rc=$?
	set -e
	if [ "$rc" -ne 0 ]; then
		fail "pgbench measured run failed for '$label' (rc=$rc): $(cat "$meas_out")"
	fi

	BENCH_TPS="$(sed -nE 's/^tps = ([0-9.]+).*/\1/p' "$meas_out" | head -n 1)"
	BENCH_LAT="$(sed -nE 's/^latency average = ([0-9.]+) ms.*/\1/p' "$meas_out" | head -n 1)"
	if [ -z "$BENCH_TPS" ] || [ -z "$BENCH_LAT" ]; then
		fail "Failed to parse pgbench output for '$label': $(cat "$meas_out")"
	fi
}

test_12_pgbench_microbenchmark() {
	if [ "$SKIP_BENCH" = "1" ]; then
		echo "  [SKIP] Test 12: pgbench micro-benchmark skipped (SKIP_BENCH=1)"
		return 0
	fi

	local tps_v lat_v tps_0 lat_0 tps_nm lat_nm tps_mc lat_mc tps_mq lat_mq
	local bench_qid bench_hits gcra_hits

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	psql_su -c "CREATE DATABASE benchdb;" >/dev/null
	"$PGBIN/pgbench" -h "$SOCK_DIR" -p "$PRIMARY_PORT" -U "$SUPERUSER" -i -s 1 benchdb >/dev/null 2>&1
	psql_su_db benchdb -c "GRANT SELECT ON pgbench_accounts, pgbench_branches, pgbench_tellers, pgbench_history TO app_user;" >/dev/null

	bench_qid="$(psql_su_db benchdb <<'SQL' | sed -nE 's/.*Query Identifier:[[:space:]]*(-?[0-9]+).*/\1/p' | head -n 1
PREPARE pgb_bench_probe(int) AS SELECT abalance FROM pgbench_accounts WHERE aid = $1;
EXPLAIN (VERBOSE) EXECUTE pgb_bench_probe(1);
SQL
)"
	if [ -z "$bench_qid" ]; then
		fail "Test 11: could not extract pgbench prepared Query Identifier"
	fi

	# Case 1: Vanilla PG (shared_preload_libraries = '', compute_query_id = 'on' for fair baseline).
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "''"
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "compute_query_id" "'on'"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	run_pgbench_case "vanilla"
	tps_v="$BENCH_TPS"; lat_v="$BENCH_LAT"

	# Reload with pgbreaker enabled and default compute_query_id = 'auto'.
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -w stop >/dev/null
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "shared_preload_libraries" "'pgbreaker'"
	set_pg_conf_guc "$PRIMARY_DATA/postgresql.conf" "compute_query_id" "'auto'"
	"$PGBIN/pg_ctl" -D "$PRIMARY_DATA" -l "$PRIMARY_LOG" -w start >/dev/null

	# Case 2: pgbreaker loaded, 0 rules.
	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null
	run_pgbench_case "pgbreaker_0_rules"
	tps_0="$BENCH_TPS"; lat_0="$BENCH_LAT"

	# Case 3: pgbreaker loaded, 100 active non-matching rules.
	psql_su >/dev/null <<'SQL'
SELECT pgbreaker.set_rule(query_id => (1000000 + g)::bigint, max_concurrency => 50)
FROM generate_series(1, 100) AS g;
SQL
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "100" "benchmark setup: 100 non-matching rules"
	run_pgbench_case "pgbreaker_100_nomatch"
	tps_nm="$BENCH_TPS"; lat_nm="$BENCH_LAT"

	# Case 4: pgbreaker loaded, 100 active rules (99 non-matching + 1 matching concurrency rule).
	psql_su -c "SELECT pgbreaker.remove_rule((SELECT max(rule_id) FROM pgbreaker.rules));" >/dev/null
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $bench_qid, max_concurrency => 1000);" >/dev/null
	assert_eq "$(psql_su -c "SELECT rule_count FROM pgbreaker.status;")" "100" "benchmark setup: 100 rules (matching concurrency)"
	run_pgbench_case "pgbreaker_100_match_conc" 1
	tps_mc="$BENCH_TPS"; lat_mc="$BENCH_LAT"
	assert_all_active_zero "after pgbench matching concurrency benchmark"

	bench_hits="$(psql_su -c "SELECT hits_total FROM pgbreaker.rules WHERE query_id = $bench_qid;")"
	assert_ge "$bench_hits" "1000" "pgbench matching concurrency rule intercepted queries (hits=$bench_hits)"

	# Case 5: pgbreaker loaded, 100 active rules (99 non-matching + 1 matching GCRA QPS rule).
	psql_su -c "SELECT pgbreaker.set_rule(query_id => $bench_qid, max_concurrency => -1, max_qps => 10000000, burst => 1000000);" >/dev/null
	run_pgbench_case "pgbreaker_100_match_qps" 1
	tps_mq="$BENCH_TPS"; lat_mq="$BENCH_LAT"
	gcra_hits="$(psql_su -c "SELECT hits_total FROM pgbreaker.rules WHERE query_id = $bench_qid;")"
	assert_ge "$gcra_hits" "1000" "pgbench matching GCRA rule intercepted queries (hits=$gcra_hits)"

	psql_su -c "SELECT pgbreaker.clear_rules();" >/dev/null

	python3 -E - "$tps_v" "$lat_v" "$tps_0" "$lat_0" "$tps_nm" "$lat_nm" "$tps_mc" "$lat_mc" "$tps_mq" "$lat_mq" \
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

print(f"  [BENCH] pgbench -n -S -M prepared -c {c} -j {j} -T {t}s (non-superuser, conc_hits={conc_hits}, gcra_hits={gcra_hits})")
print(f"  {'Scenario':<38} {'TPS':>12} {'Avg Lat (ms)':>14} {'TPS Delta':>12}")
print(f"  {'-'*38} {'-'*12} {'-'*14} {'-'*12}")
for name, tps, lat in cases:
    delta = ((tps - tps_v) / tps_v) * 100.0
    print(f"  {name:<38} {tps:>12.1f} {lat:>14.3f} {delta:>+11.2f}%")
PY

	pass_suite "Test 12: pgbench micro-benchmark completed cleanly (active_count=0)"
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
test_11_pg_stat_statements_coload
test_12_pgbench_microbenchmark

echo "=== ALL $PASS_COUNT PG SUITES PASSED ($ASSERT_COUNT assertions, 0 leaks) ==="
