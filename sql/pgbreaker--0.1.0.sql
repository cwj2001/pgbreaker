-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pgbreaker" to load this file. \quit

-- ---------------------------------------------------------------------------
-- 5 Control Functions
-- ---------------------------------------------------------------------------

-- 1. Emergency one-shot circuit breaker trip for a query_id
CREATE FUNCTION trip(
    query_id bigint
)
RETURNS integer
AS 'MODULE_PATHNAME', 'pgb_sql_trip'
LANGUAGE C STRICT VOLATILE;

-- 2. Idempotent rule upsert keyed on (query_id, db_name, role_name)
CREATE FUNCTION set_rule(
    query_id bigint DEFAULT 0,
    db_name text DEFAULT NULL,
    role_name text DEFAULT NULL,
    max_concurrency integer DEFAULT -1,
    max_qps integer DEFAULT -1,
    burst integer DEFAULT 0,
    shadow boolean DEFAULT false
)
RETURNS integer
AS 'MODULE_PATHNAME', 'pgb_sql_set_rule'
LANGUAGE C VOLATILE;

-- 3. Remove a single rule by rule_id
CREATE FUNCTION remove_rule(
    rule_id integer
)
RETURNS boolean
AS 'MODULE_PATHNAME', 'pgb_sql_remove_rule'
LANGUAGE C STRICT VOLATILE;

-- 4. Clear all active rules
CREATE FUNCTION clear_rules()
RETURNS integer
AS 'MODULE_PATHNAME', 'pgb_sql_clear_rules'
LANGUAGE C STRICT VOLATILE;

-- 5. Reset cumulative hit/reject/shadow counters (never touches active_count)
CREATE FUNCTION reset_stats()
RETURNS void
AS 'MODULE_PATHNAME', 'pgb_sql_reset_stats'
LANGUAGE C STRICT VOLATILE;

-- ---------------------------------------------------------------------------
-- 2 Observability Views (backed by SRFs)
-- ---------------------------------------------------------------------------

CREATE FUNCTION rules_view(
    OUT rule_id integer,
    OUT query_id bigint,
    OUT db_oid oid,
    OUT db_name text,
    OUT role_oid oid,
    OUT role_name text,
    OUT max_concurrency integer,
    OUT max_qps integer,
    OUT burst integer,
    OUT shadow boolean,
    OUT active_count integer,
    OUT hits_total bigint,
    OUT rejects_total bigint,
    OUT shadows_total bigint
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pgb_sql_rules_view'
LANGUAGE C STRICT VOLATILE;

CREATE VIEW rules AS
    SELECT * FROM @extschema@.rules_view();

CREATE FUNCTION status_view(
    OUT enabled boolean,
    OUT shadow boolean,
    OUT log_rejects boolean,
    OUT rule_epoch bigint,
    OUT rule_count integer,
    OUT max_rules integer,
    OUT persist_path text
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pgb_sql_status_view'
LANGUAGE C STRICT VOLATILE;

CREATE VIEW status AS
    SELECT * FROM @extschema@.status_view();

-- ---------------------------------------------------------------------------
-- Privileges (defense-in-depth alongside C-level superuser() checks)
-- ---------------------------------------------------------------------------

GRANT USAGE ON SCHEMA @extschema@ TO PUBLIC;

REVOKE ALL ON FUNCTION trip(bigint) FROM PUBLIC;
REVOKE ALL ON FUNCTION set_rule(bigint, text, text, integer, integer, integer, boolean) FROM PUBLIC;
REVOKE ALL ON FUNCTION remove_rule(integer) FROM PUBLIC;
REVOKE ALL ON FUNCTION clear_rules() FROM PUBLIC;
REVOKE ALL ON FUNCTION reset_stats() FROM PUBLIC;

GRANT SELECT ON @extschema@.rules TO PUBLIC;
GRANT SELECT ON @extschema@.status TO PUBLIC;
