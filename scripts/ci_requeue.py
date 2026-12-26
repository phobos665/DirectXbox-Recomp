#!/usr/bin/env python3
"""Ask again for CI jobs that GitHub never gave a machine.

A job waits at most about 15 minutes for a hosted runner. After that GitHub
cancels it ("The job was not acquired by Runner of type hosted even after
multiple attempts") and does not try again. The macOS queue is often longer
than that, so most macOS jobs ended without running a single step.

This looks at the newest CI run of main and of every open pull request, and
re-runs its unfinished jobs when that is the only reason any of them did not
pass. A run with a real failure, or one somebody cancelled, is left alone.
.github/workflows/requeue.yml runs it on a schedule.

    GITHUB_TOKEN=... python scripts/ci_requeue.py owner/repo [--dry-run]
"""

import argparse
import json
import os
import sys
import urllib.error
import urllib.request

NOT_ACQUIRED = "was not acquired by Runner"
PASSED = ("success", "skipped", "neutral")


def github(repo, token):
    def call(path, method="GET"):
        request = urllib.request.Request(
            f"https://api.github.com/repos/{repo}{path}", method=method,
            headers={"Accept": "application/vnd.github+json",
                     "Authorization": f"Bearer {token}",
                     "User-Agent": "ci-requeue"})
        with urllib.request.urlopen(request, timeout=30) as response:
            body = response.read()
        return json.loads(body) if body else None
    return call


def current_runs(call, workflow):
    """The newest run of main and of each open pull request's last commit."""
    main = call(f"/actions/workflows/{workflow}/runs"
                "?branch=main&event=push&per_page=1")["workflow_runs"]
    yield from main
    for pull in call("/pulls?state=open&per_page=100"):
        yield from call(f"/actions/workflows/{workflow}/runs?event=pull_request"
                        f"&head_sha={pull['head']['sha']}&per_page=1")["workflow_runs"]


def verdict(call, run, attempts):
    """(whether to re-run, why)."""
    if run["status"] != "completed":
        return False, "still running"
    if run["conclusion"] in PASSED:
        return False, "passed"
    jobs = call(f"/actions/runs/{run['id']}/jobs?per_page=100")["jobs"]
    waiting = []
    for job in jobs:
        if job["conclusion"] in PASSED:
            continue
        notes = [] if job["runner_name"] else call(f"/check-runs/{job['id']}/annotations")
        if not any(NOT_ACQUIRED in (note["message"] or "") for note in notes):
            return False, f"{job['name']}: {job['conclusion']}"
        waiting.append(job["name"])
    if not waiting:
        return False, "no unfinished job"
    if run["run_attempt"] >= attempts:
        return False, f"asked {run['run_attempt']} times already"
    return True, "never got a machine: " + ", ".join(waiting)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("repo")
    parser.add_argument("--workflow", default="ci.yml")
    parser.add_argument("--attempts", type=int, default=12)
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)

    call = github(args.repo, os.environ["GITHUB_TOKEN"])
    failed = 0
    for run in current_runs(call, args.workflow):
        again, why = verdict(call, run, args.attempts)
        print(f"{run['head_branch']} {run['head_sha'][:8]}: "
              f"{'re-run' if again else 'leave'} ({why})")
        if again and not args.dry_run:
            try:
                call(f"/actions/runs/{run['id']}/rerun-failed-jobs", "POST")
            except urllib.error.HTTPError as error:
                print(f"  refused: {error}", file=sys.stderr)
                failed = 1
    return failed


if __name__ == "__main__":
    sys.exit(main())
