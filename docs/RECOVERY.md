# Recovery checks

Each test owns a synthetic game ID and removes its rows. Run against a dedicated PostgreSQL 15 test database as the schema owner. The marker failure test installs a trigger scoped to its game, then removes it.

| Failure or retry | Risk in the original code | Required state after the fix |
| --- | --- | --- |
| Reject the done marker after COPY | The first transaction can leave 50 orphan rows. A retry hits duplicate keys. | Zero rows and no done marker before retry. A fresh connection inserts 50. |
| Bad timestamp in the final COPY row | A failed import can leave a stale error message on success. | No done marker. Corrected input succeeds and clears the error. |
| Writer exits immediately after commit | The caller may retry a successful import. | A fresh writer skips the game. |
| Two simultaneous retries | Both writers can pass the initial check. A late error can replace success. | One insert, one skip, zero errors. |
| Stalled WebSocket reader | Unsent bytes can accumulate across flushes. | Disconnect the reader before outstanding bytes exceed 256 KiB. |

Each successful recovery checks every persisted field for actions 1–50, including the composite event key, and exactly one completion record with count 50. Existing orphan rows from earlier imports require a separate audit.

## Reproduce

Install the dependencies in the CI workflow and use CTest 3.21 or later. From the fixed checkout, create a second worktree to exercise the original implementation with the same tests and benchmark.

```bash
export CORTEX_TEST_DB='host=localhost port=5432 dbname=cortex_test'
export CORTEX_RUN_DB_TESTS=1
psql "$CORTEX_TEST_DB" -v ON_ERROR_STOP=1 -f sql/schema.sql
git worktree add --detach ../cortex-before HEAD
git -C ../cortex-before restore --source=61a10baeb9e0f9d7f02eceff40852aef7315d17f -- \
  include/etl/BulkInserter.hpp src/etl/BulkInserter.cpp \
  include/serving/HttpServer.hpp src/serving/Connection.cpp
for tree in ../cortex-before .; do
  cmake -S "$tree" -B "$tree/build" -DCMAKE_BUILD_TYPE=Release
  cmake --build "$tree/build" --target cortex_tests cortex_ws_backpressure -j2
done
# The old implementation should fail the rollback and pending-write checks.
ctest --test-dir ../cortex-before/build --output-on-failure -R 'StopBeforeCommit|PendingWritesCountAfterFlush'
```

Run the corrected fixtures twice on the same database. CI rejects missing and skipped database tests in either report.

```bash
for pass in first second; do
  (cd build && ctest --output-on-failure -R 'BulkInserterTest|WebSocketBackpressure' --output-junit "$pass.xml")
done
python3 scripts/check_db_tests.py build/first.xml build/second.xml
ulimit -n 4096
for pct in 0 1 10; do
  for tree in ../cortex-before .; do
    "$tree/build/cortex_ws_backpressure" "$pct"
  done
done
```

The benchmark drives 1,000 local socket pairs through the WebSocket output path. Each process sends 120 payloads of 4 KiB at 20 Hz. Slow peers stop reading after upgrade. Healthy p99 covers injection through receipt. The benchmark samples unsent userspace bytes after each flush and records peak process RSS, disconnects and healthy readers still missing frames after a one-second drain. Compare runs at the same observed rate. The harness excludes TCP, the server event loop and upstream processing.
