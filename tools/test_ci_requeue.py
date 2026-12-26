"""tests for scripts/ci_requeue.py: which CI runs are asked for again."""

import importlib.util
from pathlib import Path

import pytest

PATH = Path(__file__).resolve().parents[1] / "scripts" / "ci_requeue.py"
SPEC = importlib.util.spec_from_file_location("ci_requeue", PATH)
ci_requeue = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ci_requeue)

LOST = "The job was not acquired by Runner of type hosted even after multiple attempts"


def job(number, conclusion, runner="", note=None):
    return {"id": number, "name": f"job {number}", "conclusion": conclusion,
            "runner_name": runner, "note": note}


def decide(jobs, status="completed", conclusion="cancelled", attempt=1):
    def call(path, method="GET"):
        if path.startswith("/check-runs/"):
            note = next(j["note"] for j in jobs if str(j["id"]) == path.split("/")[2])
            return [{"message": note}] if note else []
        return {"jobs": jobs}
    run = {"id": 1, "status": status, "conclusion": conclusion, "run_attempt": attempt}
    return ci_requeue.verdict(call, run, 12)[0]


OK = job(1, "success", "linux")


@pytest.mark.parametrize("expected, jobs, extra", [
    (True, [OK, job(2, "cancelled", note=LOST)], {}),
    (False, [OK, job(2, "cancelled")], {}),                           # by a person
    (False, [job(1, "failure", "linux"), job(2, "cancelled", note=LOST)], {}),
    (False, [OK, job(2, "cancelled", note=LOST)], {"attempt": 12}),
    (False, [OK], {"conclusion": "success"}),
    (False, [OK, job(2, None)], {"status": "in_progress", "conclusion": None}),
])
def test_only_runs_that_lacked_a_machine(expected, jobs, extra):
    assert decide(jobs, **extra) is expected
