"""Require a successful, non-skipped CTest result for every recovery case."""
import sys
from xml.etree import ElementTree

REQUIRED = {
    "BulkInserterTest." + case
    for case in (
        "InsertAndSkipDuplicate", "IsGameLoaded", "StopBeforeCommit",
        "StopAfterCommit", "ConcurrentRetry", "CopyFailureThenRetry",
    )
}

if len(sys.argv) != 3:
    raise SystemExit("Expected two CTest --output-junit reports")
for filename in sys.argv[1:]:
    passed = {
        case.get("name") for case in ElementTree.parse(filename).iter("testcase")
        if case.get("status") == "run"
        and not any(child.tag in {"failure", "error", "skipped"} for child in case)
    }
    if REQUIRED - passed:
        raise SystemExit(f"{filename}: missing or unsuccessful: {sorted(REQUIRED - passed)}")
    print(f"{filename}: verified {len(REQUIRED)} database tests")
