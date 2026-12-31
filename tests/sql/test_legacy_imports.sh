#!/usr/bin/env bash
# Exercise the actual report against temporary tables, including a legacy
# progress table without the current (season, game_id) primary key.
set -euo pipefail
cd "$(dirname "$0")/../.."
{
cat <<'SQL'
BEGIN;
CREATE TEMP TABLE games (game_id text, season smallint);
CREATE TEMP TABLE play_events (game_id text, event_id bigint, action_number int);
CREATE TEMP TABLE etl_progress (game_id text, season smallint, status text, event_count int);
INSERT INTO pg_temp.games VALUES ('conflict', 2024), ('good', 2023);
INSERT INTO pg_temp.play_events VALUES
    ('good',1,1), ('orphan',2,1), ('partial',3,1), ('error',4,1),
    ('wrong',5,1), ('mixed',6,1), ('conflict',7,1), ('repeat',8,1),
    ('repeat',8,2), ('repeat',9,2), ('repeated_marker',10,1);
INSERT INTO pg_temp.etl_progress VALUES
    ('good',2023,'done',1), ('retryable',2023,'error',0),
    ('partial',2023,'partial',0), ('error',2023,'error',0),
    ('wrong',2023,'done',2), ('empty',2023,'done',0), ('missing',2023,'done',5),
    ('mixed',2023,'done',2), ('mixed',2024,'done',3), ('conflict',2023,'done',2),
    ('repeat',2023,'done',3), ('repeated_marker',2023,'done',1),
    ('repeated_marker',2023,'done',1);
CREATE TEMP TABLE report AS
SQL
cat sql/audit_legacy_imports.sql
cat <<'SQL'
DO $$
BEGIN
    IF (SELECT jsonb_object_agg(game_id, issues) FROM report) IS DISTINCT FROM '{
        "orphan":["orphan_rows"], "partial":["partial_with_rows"], "error":["error_with_rows"],
        "wrong":["done_count_mismatch"], "empty":["done_without_rows"],
        "missing":["done_without_rows"], "mixed":["ambiguous_season"],
        "conflict":["ambiguous_season"], "repeat":["duplicate_event_id","duplicate_action"],
        "repeated_marker":["duplicate_marker"]
    }'::jsonb OR (SELECT count(*) FROM report) <> 10
    OR NOT EXISTS (SELECT FROM report WHERE game_id='repeat' AND event_rows=3
                   AND duplicate_event_ids=ARRAY[8]::bigint[] AND duplicate_actions=ARRAY[2])
    OR NOT EXISTS (SELECT FROM report WHERE game_id='mixed' AND event_rows=1
                   AND jsonb_array_length(markers)=2 AND game_season IS NULL)
    THEN RAISE EXCEPTION 'Unexpected audit output: %', (SELECT jsonb_agg(r) FROM report r);
    END IF;
END $$;
ROLLBACK;
SQL
} | psql -X -v ON_ERROR_STOP=1 "${CORTEX_TEST_DB:?Set CORTEX_TEST_DB to a test database}"
