# Recovery checks

Each test owns a synthetic game ID and removes its rows. Run against a dedicated PostgreSQL 15 test database as the schema owner. The marker failure test installs a trigger scoped to its game, then removes it.

| Failure or retry | Risk in the original code | Required state after the fix |
| --- | --- | --- |
| Reject the done marker after COPY | The first transaction can leave 50 orphan rows. A retry hits duplicate keys. | Zero rows and no done marker before retry. A fresh connection inserts 50. |
| Bad timestamp in the final COPY row | A failed import can leave a stale error message on success. | No done marker. Corrected input succeeds and clears the error. |
| Writer exits immediately after commit | The caller may retry a successful import. | A fresh writer skips the game. |
| Two simultaneous retries | Both writers can pass the initial check. A late error can replace success. | One insert, one skip, zero errors. |
| Stalled WebSocket reader | Unsent bytes can accumulate across flushes. | Disconnect the reader before outstanding bytes exceed 256 KiB. |

Each successful recovery checks every persisted field for actions 1–50, including the composite event key, and exactly one completion record with count 50. Before replaying an older import, check for existing rows that would conflict with COPY.

## Inspect older imports

Run the [read-only audit](../sql/audit_legacy_imports.sql) with access to `games`, `play_events` and `etl_progress`. It scans and sorts events across all partitions. On a large database, schedule it during quiet hours or use a replica.

```bash
PGOPTIONS='-c default_transaction_read_only=on' psql -X -v ON_ERROR_STOP=1 "$CORTEX_DB" -f sql/audit_legacy_imports.sql
```

Each result identifies one game and lists its recorded season, markers, event count and suspected problems. Review rows without markers, partial or error markers with rows, and done markers with missing or miscounted events. Repeated event IDs and action numbers within a game are listed even when timestamps differ. The current primary key permits the same event ID at two timestamps.

Events carry no season. Multiple marker seasons or a conflict with the games table produce `ambiguous_season`. The audit compares counts only for a single, nonconflicting marker. A missing season stays null. Check the original feed before replaying a flagged game. An empty report cannot establish that every event value matches the feed.

Run `CORTEX_TEST_DB=cortex_test bash tests/sql/test_legacy_imports.sh` to verify the report against temporary tables. The fixture rolls back at the end.

## Reproduce

Use Linux with the CI dependencies, Ninja and a dedicated test database initialized with `sql/schema.sql`. The comparison uses the Release build in `build/` or configures it if absent. Allow at least 4,096 open files per process.

```bash
CORTEX_TEST_DB='host=localhost port=5432 dbname=cortex_test' python3 scripts/compare_recovery.py
```

The command builds only the recovery tests and benchmark. It copies the current source into a temporary directory and restores the two changed implementation/header pairs from `61a10baeb9e0f9d7f02eceff40852aef7315d17f`, fetching that commit from `origin` if missing. Both builds use the current fixtures. The original code must leave 50 rows after marker rejection, insert zero rows on retry and accept the extra WebSocket frame. The corrected code must pass both tests. The script verifies fixture cleanup after each run, then prints paired measurements for 0%, 1% and 10% stopped readers.

To opt into the comparison for a pull request, include `[compare-recovery]` in the head commit message. The Linux Release job reads that message on the normal PR build. Later untagged commits run only the current benchmark. Editing the PR description does not trigger a build.

The benchmark drives 1,000 local socket pairs through the WebSocket output path. Each process sends 120 payloads of 4 KiB at 20 Hz. Slow peers stop reading after upgrade. Healthy p99 covers injection through receipt. The benchmark samples unsent userspace bytes after each flush and records peak process RSS, disconnects and healthy readers still missing frames after a one-second drain. Compare runs at the same observed rate. The harness excludes TCP, the server event loop and upstream processing.
