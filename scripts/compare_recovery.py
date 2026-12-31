"""Compare the pinned implementation and current code with identical fixtures."""
import os
from pathlib import Path
import resource
import shutil
import subprocess
import tempfile
from xml.etree import ElementTree

BASE = "61a10baeb9e0f9d7f02eceff40852aef7315d17f"
ROOT = Path(__file__).resolve().parents[1]
EXPECTED = {
    "BulkInserterTest.StopBeforeCommit": (
        "rows after marker rejection=50", "rows inserted on retry=0",
    ),
    "WebSocketBackpressure.PendingWritesCountAfterFlush": (
        "accepted second frame after partial write",
    ),
}


def prepare_baseline(directory):
    # Use the same fixtures, benchmark, CMake flags and third-party dependencies.
    # No changes to the working tree, index, or running application's binaries.
    if subprocess.run(["git", "cat-file", "-e", BASE + "^{commit}"],
                      stderr=subprocess.DEVNULL).returncode:
        subprocess.run(["git", "fetch", "--depth=1", "--no-tags", "origin", BASE], check=True)
    shutil.copy(ROOT / "CMakeLists.txt", directory)
    for folder in ("include", "src", "tests", "proto"):
        shutil.copytree(ROOT / folder, directory / folder)
    for path in ("include/etl/BulkInserter.hpp", "src/etl/BulkInserter.cpp",
                 "include/serving/HttpServer.hpp", "src/serving/Connection.cpp"):
        (directory / path).write_bytes(subprocess.check_output(["git", "show", f"{BASE}:{path}"]))


def build(source):
    directory = source / "build"
    options = []
    if source != ROOT:
        for dep in ("nlohmann_json", "rapidcheck"):
            path = ROOT / "build" / "_deps" / (dep + "-src")
            options.append(f"-DFETCHCONTENT_SOURCE_DIR_{dep.upper()}={path}")
    if not (directory / "CMakeCache.txt").exists():
        subprocess.run(["cmake", "-S", source, "-B", directory, "-G", "Ninja",
                        "-DCMAKE_BUILD_TYPE=Release", *options], check=True)
    cache = (directory / "CMakeCache.txt").read_text().splitlines()
    if not any(s.startswith("CMAKE_BUILD_TYPE:") and s.endswith("=Release") for s in cache):
        raise SystemExit("A Linux Release build is required for both variants")
    subprocess.run(["cmake", "--build", directory, "--target", "cortex_recovery_tests",
                    "cortex_ws_backpressure", "-j", str(len(os.sched_getaffinity(0)))], check=True)
    return directory


def fixture_state():
    # Only count synthetic records and fixture DDL. Never touch other games.
    sql = """
    SELECT (SELECT count(*) FROM play_events WHERE game_id LIKE '9%'),
           (SELECT count(*) FROM etl_progress WHERE game_id LIKE '9%'),
           (SELECT count(*) FROM pg_trigger WHERE tgname ~ '^reject_done_[0-9]+$'),
           (SELECT count(*) FROM pg_proc WHERE proname ~ '^reject_done_[0-9]+$')
    """
    return subprocess.check_output(["psql", os.environ["CORTEX_TEST_DB"],
                                    "-XAt", "-v", "ON_ERROR_STOP=1", "-c", sql])


def verify(report, returncode, baseline):
    cases = list(ElementTree.parse(report).iter("testcase"))
    if len(cases) != len(EXPECTED) or returncode != int(baseline):
        raise SystemExit("Unexpected test count or exit code")
    pending = EXPECTED.copy()
    for case in cases:
        name = case.get("classname") + "." + case.get("name")
        if (name not in pending or case.get("status") != "run"
                or case.find("skipped") is not None or case.find("error") is not None):
            raise SystemExit(f"Unexpected or skipped test: {name}")
        markers = pending.pop(name)
        failures = case.findall("failure")
        details = "\n".join(node.get("message", "") for node in failures)
        if (baseline and not all(m in details for m in markers)) or (not baseline and failures):
            raise SystemExit(f"Unexpected outcome: {name}")
        print(f"{name} verified", ", ".join(markers) if baseline else "passed", flush=True)


def main():
    os.chdir(ROOT)
    if not os.environ.get("CORTEX_TEST_DB"):
        raise SystemExit("Set CORTEX_TEST_DB to a dedicated test database with sql/schema.sql applied")
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < 4096:
        if hard != resource.RLIM_INFINITY and hard < 4096:
            raise SystemExit("The socket benchmark requires a file limit of 4096")
        resource.setrlimit(resource.RLIMIT_NOFILE, (4096, hard))
    os.environ["CORTEX_RUN_DB_TESTS"] = "1"
    with tempfile.TemporaryDirectory() as temp:
        before = Path(temp)
        prepare_baseline(before)
        current = build(ROOT)
        original = build(before)
        variants = [(BASE[:7], original), ("current", current)]
        for label, folder in variants:
            print(f"Testing {label}", flush=True)
            report = before / f"{label}.xml"
            initial = fixture_state()
            run = subprocess.run([folder / "cortex_recovery_tests",
                                  "--gtest_filter=" + ":".join(EXPECTED),
                                  f"--gtest_output=xml:{report}"], timeout=60)
            if fixture_state() != initial:
                raise SystemExit(f"{label} left fixture data behind")
            print(f"{label} fixture cleanup verified", flush=True)
            verify(report, run.returncode, folder == original)
        for pct in ("0", "1", "10"):
            for label, folder in variants:
                print(f"Benchmark {label}, {pct}% stopped readers", flush=True)
                subprocess.run([folder / "cortex_ws_backpressure", pct], check=True, timeout=60)


if __name__ == "__main__":
    main()
