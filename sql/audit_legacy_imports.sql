-- One row per suspect game. Events have no season, so never apportion them
-- across markers or infer a season from a game ID or timestamp.
WITH ranked AS (
    SELECT game_id, event_id, action_number,
           row_number() OVER (PARTITION BY game_id, event_id) AS event_n,
           row_number() OVER (PARTITION BY game_id, action_number) AS action_n
    FROM play_events
), events AS (
    SELECT game_id, count(*) AS event_rows,
           array_agg(event_id ORDER BY event_id) FILTER (WHERE event_n = 2) AS duplicate_event_ids,
           array_agg(action_number ORDER BY action_number) FILTER (WHERE action_n = 2) AS duplicate_actions
    FROM ranked
    GROUP BY game_id
), progress AS (
    SELECT game_id, count(*) AS marker_count, count(DISTINCT p.season) AS season_count,
           bool_or(p.season <> g.season) AS season_conflict,
           bool_or(p.status = 'partial') AS partial, bool_or(p.status = 'error') AS failed,
           max(event_count) FILTER (WHERE p.status = 'done') AS done_count,
           jsonb_agg(jsonb_build_object('season', p.season, 'status', p.status, 'count', event_count)
                     ORDER BY p.season, p.status, event_count) AS markers
    FROM etl_progress p LEFT JOIN games g USING (game_id)
    GROUP BY game_id
), audit AS (
    SELECT game_id, g.season AS game_season, markers, coalesce(event_rows, 0) AS event_rows,
           duplicate_event_ids, duplicate_actions,
           array_remove(ARRAY[
               CASE WHEN marker_count IS NULL THEN 'orphan_rows' END,
               CASE WHEN event_rows > 0 AND partial THEN 'partial_with_rows' END,
               CASE WHEN event_rows > 0 AND failed THEN 'error_with_rows' END,
               CASE WHEN season_count > 1 OR season_conflict THEN 'ambiguous_season' END,
               CASE WHEN marker_count > season_count THEN 'duplicate_marker' END,
               CASE WHEN done_count IS NOT NULL AND event_rows IS NULL THEN 'done_without_rows' END,
               CASE WHEN marker_count = 1 AND season_conflict IS NOT TRUE AND done_count <> event_rows
                    THEN 'done_count_mismatch' END,
               CASE WHEN duplicate_event_ids IS NOT NULL THEN 'duplicate_event_id' END,
               CASE WHEN duplicate_actions IS NOT NULL THEN 'duplicate_action' END
           ], NULL) AS issues
    FROM events FULL JOIN progress USING (game_id)
    LEFT JOIN games g USING (game_id)
)
SELECT * FROM audit WHERE cardinality(issues) > 0 ORDER BY game_id;
