-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pgbreaker" to load this file. \quit

-- Guard against pre-existing poisoned or untrusted schemas before creating objects.
DO $$
DECLARE
    v_nspoid     oid;
    v_owner_su   boolean;
    v_bad_create boolean;
    v_has_objs   boolean;
BEGIN
    SELECT n.oid, r.rolsuper
    INTO v_nspoid, v_owner_su
    FROM pg_catalog.pg_namespace n
    JOIN pg_catalog.pg_roles r ON r.oid = n.nspowner
    WHERE n.nspname = '@extschema@';

    IF v_nspoid IS NULL OR NOT COALESCE(v_owner_su, false) THEN
        RAISE EXCEPTION 'pgbreaker schema must be owned by a superuser'
            USING ERRCODE = '42501';
    END IF;

    SELECT pg_catalog.has_schema_privilege('public', v_nspoid, 'CREATE')
        OR EXISTS (
            SELECT 1
            FROM pg_catalog.pg_roles r
            WHERE NOT r.rolsuper
              AND pg_catalog.has_schema_privilege(r.oid, v_nspoid, 'CREATE')
        )
    INTO v_bad_create;

    IF v_bad_create THEN
        RAISE EXCEPTION 'pgbreaker schema must not grant CREATE to non-superusers'
            USING ERRCODE = '42501';
    END IF;

    SELECT EXISTS (
        SELECT 1 FROM pg_catalog.pg_class WHERE relnamespace = v_nspoid
    ) OR EXISTS (
        SELECT 1 FROM pg_catalog.pg_proc WHERE pronamespace = v_nspoid
    ) OR EXISTS (
        SELECT 1 FROM pg_catalog.pg_type WHERE typnamespace = v_nspoid
    )
    INTO v_has_objs;

    IF v_has_objs THEN
        RAISE EXCEPTION 'pgbreaker schema must not contain pre-existing relations, functions, or types'
            USING ERRCODE = '42710';
    END IF;
END;
$$;

-- ---------------------------------------------------------------------------
-- 5 Control Functions (non-transactional; rule mutators persist to disk,
-- reset_stats() is memory-only)
-- ---------------------------------------------------------------------------

-- 1. Emergency one-shot circuit breaker trip for a non-zero query_id
CREATE FUNCTION trip(
    query_id bigint
)
RETURNS integer
AS 'MODULE_PATHNAME', 'pgb_sql_trip'
LANGUAGE C VOLATILE;

-- 2. Idempotent rule upsert keyed on (query_id, db_oid, role_oid);
--    db_name and role_name are lookup inputs resolved to OIDs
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
LANGUAGE C VOLATILE;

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
    OUT persist_path text,
    OUT persisted boolean
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pgb_sql_status_view'
LANGUAGE C STRICT VOLATILE;

CREATE VIEW status AS
    SELECT * FROM @extschema@.status_view();

-- ---------------------------------------------------------------------------
-- Privileges (least privilege; defense-in-depth alongside C superuser() checks)
-- ---------------------------------------------------------------------------

REVOKE ALL ON SCHEMA @extschema@ FROM PUBLIC;

REVOKE ALL ON FUNCTION @extschema@.trip(bigint) FROM PUBLIC;
REVOKE ALL ON FUNCTION @extschema@.set_rule(bigint, text, text, integer, integer, integer, boolean) FROM PUBLIC;
REVOKE ALL ON FUNCTION @extschema@.remove_rule(integer) FROM PUBLIC;
REVOKE ALL ON FUNCTION @extschema@.clear_rules() FROM PUBLIC;
REVOKE ALL ON FUNCTION @extschema@.reset_stats() FROM PUBLIC;

REVOKE ALL ON FUNCTION @extschema@.rules_view() FROM PUBLIC;
REVOKE ALL ON FUNCTION @extschema@.status_view() FROM PUBLIC;
REVOKE ALL ON @extschema@.rules FROM PUBLIC;
REVOKE ALL ON @extschema@.status FROM PUBLIC;

-- Grant read-only observability to pg_read_all_stats (inherited by pg_monitor).
GRANT USAGE ON SCHEMA @extschema@ TO pg_read_all_stats;
GRANT EXECUTE ON FUNCTION @extschema@.rules_view() TO pg_read_all_stats;
GRANT EXECUTE ON FUNCTION @extschema@.status_view() TO pg_read_all_stats;
GRANT SELECT ON @extschema@.rules TO pg_read_all_stats;
GRANT SELECT ON @extschema@.status TO pg_read_all_stats;
