#!/usr/bin/env python3
"""
Is this branch worse than its base? An A/B regression pass over the titles.

    py -3 scripts/regress.py <change-ref> [--base origin/main] [--titles a,b,...]

Two persistent worktrees, games/_regress/base and games/_regress/change, are
moved to the two refs. Each title is lifted only as far back as the diff
requires and built incrementally, one title at a time, then run on both sides
-- one driven and one idle run per side, titles in parallel -- and the result
is a table plus a frame comparison.

Why it is built this way. A pass used to take one to two hours, and almost
none of that was the runs. Measured on 3 Oct 2026:

  * Fresh worktrees meant cold builds. Moving a built worktree to the next
    commit leaves every untouched generated chunk compiled: a runtime-only
    change relinked six titles in 47 s, a lifter change (#159) lifted and
    rebuilt them in 8.5 min, against an hour cold.
  * Several titles built at once fought over the CPU. Each title already
    compiles its chunks in parallel (/MP), so two to four at a time ran 80
    compilers on 20 threads: TimeSplitters 2 took 748 s that way and 221 s
    alone. So builds here are sequential; only the runs are parallel.
  * Most changes do not need a full lift. A src/ change needs none, and a
    translator change only the last stage (40-90 s, against 4-9 min).
    Each work dir remembers which commit produced its stages (stamp.json),
    and the start stage is chosen from the diff since then.

Every run gets a fresh RECOMP_SAVE_DIR and reads the game through a mirror
(asset folders linked, TDATA/CACHE copied, UDATA never), so the player's saves
and game folders are never touched. Launcher settings a player tuned
(%APPDATA%/xboxrecomp/titles/*.conf) are pinned back to defaults through the
environment, which wins over the file.

Those save folders are disk images, about 90% of what a pass writes, so once
the report is written they are deleted, except those of a title that crashed,
drew nothing or came out worse. --keep-saves keeps them all.

Nothing runs while a title is already running: that is someone playing.

Off Windows (macOS, Linux) the same pass works with three differences: the
builds are Ninja into titles/<title>/build/Release/, every run is muted and
in the background (compat_matrix.background_env, the switches the agents'
run-title.sh uses), and the runs go one title at a time unless --jobs says
otherwise. --build-prefix wraps each build command (e.g. a build-slot script
and `nice`), so a pass shares the machine politely.
"""

import argparse
import concurrent.futures
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
ROOT = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
import compat_matrix as cm  # noqa: E402  (run_title, discover, default_input_seq)


def _main_checkout():
    """The checkout that owns .git: the game folders live only there, and the
    regress area is shared by whichever worktree runs this script."""
    r = subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
                       cwd=ROOT, capture_output=True, text=True)
    return Path(r.stdout.strip()).parent if r.returncode == 0 else ROOT


MAIN = _main_checkout()
GAMES = MAIN / "games"
REGRESS = GAMES / "_regress"
MIRROR = REGRESS / "mirror"
SIDES = ("base", "change")

DEFAULT_TITLES = ["timesplitters2", "blinx", "futureperfect", "outrun2", "black",
                  "mvc2", "mkda", "burnout2"]

# Third-party trees a title build needs. Submodules and the two unpacked
# toolchains are not part of a worktree checkout, so they are linked in from
# this checkout.
THIRD_PARTY = ["SDL", "volk", "Vulkan-Headers", "VulkanMemoryAllocator",
               "XbSymbolDatabase", "dxc", "ffmpeg", "libsamplerate", "miniupnp"]

# Which paths force which pipeline stage. "parse" reruns everything.
STAGE_PATHS = {
    "parse": ["tools/xbe_parser"],
    "disasm": ["tools/disasm", "tools/func_id", "tools/xdk_symbols",
               "config/seeds", "scripts/recompile.py"],
    "lift": ["tools/recomp", "templates", "src/hle", "config"],
}

# Launcher settings back to defaults (recomp_config_lookup: the env wins).
PIN_ENV = {"RECOMP_RES_SCALE": "1", "RECOMP_ANISO": "1", "RECOMP_WIDESCREEN": "0",
           "RECOMP_FPS_OVERLAY": "0", "RECOMP_FRAME_INTERP": "0", "RECOMP_VRR": "0",
           "RECOMP_FULLSCREEN": "0", "RECOMP_MUTE": "1",
           # Never in front: a pass runs for minutes while someone is at the
           # machine, and on Windows each title took the focus as it started.
           "RECOMP_WINDOW_BACKGROUND": "1"}
# The idle run's input script: nothing for an hour. With no script at all a
# pad left connected is read by the background window too -- a resting
# stick's drift walks a front end -- and the two sides stop being the same
# run. A script owns the pad (input_host.c, seq_owns_pad).
IDLE_INPUT_SEQ = "3600000:back"
# OutRun 2 hangs at the AM2 logo on several cores without this.
TITLE_ENV = {"outrun2": {"RECOMP_GUEST_ONE_CPU": "1"}}

FPS_RE = re.compile(r"\[FPS\] t=\s*([\d.]+)s\s+([\d.]+) fps \((\d+) swaps\)")


def log(msg):
    print(f"[regress {time.strftime('%H:%M:%S')}] {msg}", flush=True)


def git(*args, cwd=ROOT, check=True):
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if check and r.returncode:
        raise SystemExit(f"git {' '.join(args)} failed in {cwd}:\n{r.stderr.strip()}")
    return r.stdout.strip()


def title_running():
    if os.name != "nt":
        # A title is started by path, so its command line has a "/" right
        # before "<name>_recomp"; a build's "--target <name>_recomp" does not.
        r = subprocess.run(["pgrep", "-f", r"/[A-Za-z0-9]+_recomp( |$)"],
                           capture_output=True, text=True)
        return r.returncode == 0 and bool(r.stdout.strip())
    out = subprocess.run(["tasklist"], capture_output=True, text=True).stdout
    return "_recomp.exe" in out


def check_nobody_playing(run_lock, why):
    """Stop if someone is playing. With --run-lock, a title that runs while
    the lock is held is a scripted run, and every run of this pass takes the
    same lock (as the agents' run-title.sh does), so the pass carries on and
    its runs queue behind it; a title running with the lock free is a person."""
    if not title_running():
        return
    if run_lock and Path(run_lock).exists():
        log("a scripted title run holds the run lock; this pass's runs will wait for it")
        return
    sys.exit(why)


# ── worktrees ──────────────────────────────────────────────────────────────

def _is_link(p):
    return p.is_symlink() or (hasattr(os.path, "isjunction") and os.path.isjunction(p))


def unlink_third_party(wt):
    """Remove the links (never their targets). git cannot run in a worktree
    while they exist: SDL's .git file points at a module path that is not
    there."""
    for name in THIRD_PARTY:
        p = wt / "third_party" / name
        if _is_link(p):
            if os.name == "nt":
                os.rmdir(p)          # removes a junction, not what it points at
            else:
                p.unlink()


def link_third_party(wt):
    for name in THIRD_PARTY:
        src, dst = MAIN / "third_party" / name, wt / "third_party" / name
        if not src.is_dir() or _is_link(dst):
            continue
        if dst.is_dir():
            if any(dst.iterdir()):
                continue             # a real checkout is there; leave it
            dst.rmdir()
        if os.name == "nt":
            subprocess.run(["cmd", "/c", "mklink", "/J", str(dst), str(src)],
                           check=True, capture_output=True)
        else:
            dst.symlink_to(src, target_is_directory=True)


def move_worktree(side, ref):
    """Put games/_regress/<side> at ref, creating it the first time."""
    wt = REGRESS / side
    sha = git("rev-parse", "--verify", f"{ref}^{{commit}}")
    if not wt.exists():
        REGRESS.mkdir(parents=True, exist_ok=True)
        git("worktree", "add", "--detach", str(wt), sha)
    else:
        unlink_third_party(wt)
        if git("rev-parse", "HEAD", cwd=wt) != sha:
            dirty = [l for l in git("status", "--porcelain", "--untracked-files=no",
                                    "--ignore-submodules=all", cwd=wt).splitlines()
                     if not l[3:].startswith("third_party/")]
            if dirty:
                raise SystemExit(f"{wt} has local changes; not moving it:\n" + "\n".join(dirty))
            git("checkout", "--detach", sha, cwd=wt)
    link_third_party(wt)
    return wt, sha


# ── lift and build ─────────────────────────────────────────────────────────

def work_dir(wt, title):
    return wt / "games" / "_pipeline" / "_regress" / title


def start_stage(wt, sha, title, force):
    """The earliest stage whose inputs changed since the stamped commits."""
    stamp_path = work_dir(wt, title) / "stamp.json"
    if force or not stamp_path.is_file():
        return "parse"
    stamp = json.loads(stamp_path.read_text())
    since = {"parse": stamp.get("parse"), "disasm": stamp.get("disasm"),
             "lift": stamp.get("lift")}
    for stage in ("parse", "disasm", "lift"):
        paths = list(STAGE_PATHS[stage])
        if stage == "lift":
            paths.append(f"titles/{title}/src/recomp_manual.c")
        if not since[stage]:
            return stage
        if git("diff", "--name-only", since[stage], sha, "--", *paths, cwd=wt):
            return stage
    return None


def lift(wt, sha, t, stage):
    work = work_dir(wt, t["name"]) / "out"
    work.mkdir(parents=True, exist_ok=True)
    xbe = t["game_dir"] / "default.xbe"
    cmd = [sys.executable, str(wt / "scripts" / "recompile.py"), str(xbe),
           "--json", str(work / "default_analysis.json"),
           "--work-dir", str(work), "--project", str(wt / "titles" / t["name"])]
    if stage != "parse":
        cmd += ["--from", stage]
    t0 = time.time()
    with open(work.parent / "lift.log", "w", encoding="utf-8", errors="replace") as f:
        rc = subprocess.run(cmd, cwd=wt, stdout=f, stderr=subprocess.STDOUT).returncode
    if rc == 0:
        stamp_path = work.parent / "stamp.json"
        stamp = json.loads(stamp_path.read_text()) if stamp_path.is_file() else {}
        for s in ("parse", "disasm", "lift")[("parse", "disasm", "lift").index(stage):]:
            stamp[s] = sha
        stamp_path.write_text(json.dumps(stamp, indent=1))
    return rc, time.time() - t0


def build(wt, name, prefix=()):
    """Incremental build; configures only the first time (the projects glob
    their generated sources with CONFIGURE_DEPENDS)."""
    project = wt / "titles" / name
    bdir = cm.build_dir(project)
    logs = work_dir(wt, name)
    logs.mkdir(parents=True, exist_ok=True)
    cmake = cm.find_cmake()
    t0 = time.time()
    with open(logs / "build.log", "w", encoding="utf-8", errors="replace") as f:
        if not (bdir / "CMakeCache.txt").is_file():
            if os.name == "nt":
                # Whichever Visual Studio is installed: CMake picks the
                # newest it finds, and CMAKE_GENERATOR in the environment
                # overrides that. This named "Visual Studio 16 2019", and on
                # a machine with only 2022 every configure failed.
                cfg = [cmake, "-S", str(project), "-B", str(bdir)]
                if not os.environ.get("CMAKE_GENERATOR"):
                    cfg += ["-A", "x64"]
            else:
                cfg = cm.configure_cmd(project)
            rc = subprocess.run([*prefix, *cfg],
                                stdout=f, stderr=subprocess.STDOUT).returncode
            if rc:
                return rc, time.time() - t0
        rc = subprocess.run([*prefix, *cm.build_cmd(project, name)],
                            stdout=f, stderr=subprocess.STDOUT).returncode
    return rc, time.time() - t0


# ── game mirrors and runs ──────────────────────────────────────────────────

def ensure_mirror(game_dir):
    dst = MIRROR / game_dir.name
    dst.mkdir(parents=True, exist_ok=True)
    for e in sorted(game_dir.iterdir()):
        target = dst / e.name
        if target.exists() or _is_link(target):
            continue
        if os.name != "nt":
            # A clone, not a link: Partition1 maps to the game folder, so a
            # link would let a run write into the real one. Copy-on-write
            # (cm.clone_path) makes the whole folder free to copy.
            if not cm.is_player_data(e.name):
                cm.clone_path(e, target)
            continue
        if e.is_dir():
            if e.name.upper().startswith("UDATA"):
                continue                     # the player's saves: never
            if e.name.upper() in ("TDATA", "CACHE"):
                shutil.copytree(e, target)   # written by the title: a copy
            elif os.name == "nt":
                subprocess.run(["cmd", "/c", "mklink", "/J", str(target), str(e)],
                               check=True, capture_output=True)
            else:
                target.symlink_to(e, target_is_directory=True)
        else:
            shutil.copy2(e, target)
    return dst


def reset_mirror(game_dir, debris):
    """Whatever the last run wrote goes to debris (never deleted); TDATA and
    CACHE start from the real folder's copy."""
    m = MIRROR / game_dir.name
    for name in ("UDATA", "TDATA", "CACHE"):
        p = m / name
        if p.exists():
            debris.mkdir(parents=True, exist_ok=True)
            p.rename(debris / name)
    for name in ("TDATA", "CACHE"):
        src = game_dir / name
        if src.is_dir():
            if os.name != "nt":
                cm.clone_path(src, m / name)
            else:
                shutil.copytree(src, m / name)


def run_once(side, wt, t, mode, seconds, out_root, run_lock=None):
    name = t["name"]
    tag = f"{side}-{mode}-{name}-{time.strftime('%H%M%S')}"
    out_dir = out_root / side / mode / name
    out_dir.mkdir(parents=True, exist_ok=True)
    save = out_root / "saves" / tag
    save.mkdir(parents=True, exist_ok=True)
    reset_mirror(t["game_dir"], out_root / "debris" / tag)
    env = dict(PIN_ENV, RECOMP_GAME_DIR=str(MIRROR / t["game_dir"].name),
               RECOMP_SAVE_DIR=str(save), **TITLE_ENV.get(name, {}))
    spec = {"name": name, "project": wt / "titles" / name,
            "exe": cm.title_exe(wt / "titles" / name, name),
            "game_dir": MIRROR / t["game_dir"].name, "fresh_saves": False,
            "run_lock": run_lock,
            "input_seq": (t.get("route") or cm.default_input_seq(seconds))
                         if mode == "driven" else IDLE_INPUT_SEQ}
    s = cm.run_title(spec, seconds, out_dir, env)
    text = (out_dir / f"{name}.err").read_text(encoding="utf-8", errors="replace") \
        if (out_dir / f"{name}.err").is_file() else ""
    live = [float(f) for _t, f, n in FPS_RE.findall(text) if int(n) > 0]
    s["fps"] = round(sum(live) / len(live), 1) if live else None
    s["save_dir"] = str(save)
    s["saves_isolated"] = "[PATH] saves in" in text and str(save) in text
    s["unresolved"] = sorted(set(re.findall(
        r"\[ICALL\] (?:unknown|unresolved (?:call |jump )?) ?target (0x[0-9A-Fa-f]+)", text)))[:5]
    s["frames"] = str(out_dir / "frames")
    s["audio"] = cm.audio_health(text)
    return s


def audio_worse(b, c):
    """Whether the change's sound is worse than the base's: it went wrong
    where the base was right, or it hears a smaller share of the voices it
    starts (more than one voice's worth), or it refuses sound the base did
    not."""
    if c is None:
        return b is not None
    if cm.audio_verdict(c) != "ok" and (b is None or cm.audio_verdict(b) == "ok"):
        return True
    if b is None:
        return False

    def share(a):
        return a["buffers_heard"] / a["buffers_used"] if a["buffers_used"] else 1.0
    used = max(b["buffers_used"], c["buffers_used"], 1)
    if share(c) < share(b) - 1.0 / used:
        return True
    return c["refused"] > 0 and b["refused"] == 0


def skipped_share(s):
    """The part of a run's draws the renderer skipped, 0-1."""
    total = s["draws"] + s["draws_skipped"]
    return s["draws_skipped"] / total if total else 0.0


def worse_reasons(b, c):
    """Why the change's run is worse than the base's; empty when it is not.

    The margins are there for run-to-run noise: the two sides never present
    exactly the same frames. A frame rate is compared only when both sides
    have one, and a fall has to be a fifth, because titles run side by side."""
    why = []
    if c["crashed"] and not b["crashed"]:
        why.append("crashed")
    elif cm.verdict_rank(c["verdict"]) < cm.verdict_rank(b["verdict"]):
        why.append(f"{b['verdict']} -> {c['verdict']}")
    if c["unresolved"] and not b["unresolved"]:
        why.append("unresolved calls")
    if skipped_share(c) > skipped_share(b) + 0.01:
        why.append(f"skipped draws {skipped_share(b):.1%} -> {skipped_share(c):.1%}")
    if b["fps"] and c["fps"] and c["fps"] < b["fps"] * 0.8:
        why.append(f"fps {b['fps']} -> {c['fps']}")
    if audio_worse(b.get("audio"), c.get("audio")):
        why.append("audio")
    return why


def saves_worth_keeping(res):
    """Whether a title's saves may help find what went wrong: any of its runs
    crashed, drew nothing or did not use its own save folder, or the change is
    worse than the base. All of the title's runs are kept or none, so that the
    sides can be compared."""
    if any(s["crashed"] or not s["swaps"] or not s["saves_isolated"]
           for s in res.values()):
        return True
    return any(worse_reasons(res[("base", mode)], res[("change", mode)])
               for mode in ("driven", "idle"))


def delete_saves(results, out_root, keep):
    """Delete the save folders this pass made, except those of the titles in
    `keep`. Returns the folders that could not be deleted."""
    saves = (out_root / "saves").resolve()
    left = []
    for name, res in results.items():
        if name in keep:
            continue
        for s in res.values():
            d = Path(s["save_dir"]).resolve()
            if d.parent != saves:            # never anything but this pass's own
                left.append(str(d))
                continue
            shutil.rmtree(d, ignore_errors=True)
            if d.exists():
                left.append(str(d))
    if saves.is_dir() and not any(saves.iterdir()):
        saves.rmdir()
    return left


def run_title_chain(t, sides, seconds, out_root, run_lock=None):
    """One driven and one idle run per side, alternating sides."""
    res = {}
    for mode, secs in (("driven", seconds), ("idle", seconds + 5)):
        for side in SIDES:
            res[(side, mode)] = run_once(side, sides[side], t, mode, secs, out_root,
                                         run_lock)
    for side in SIDES:
        reset_mirror(t["game_dir"], out_root / "debris" / f"{side}-end-{t['name']}")
    return t["name"], res


def bmp_diff(x, y):
    """Mean |difference| (0-255) of two captures, sampled; None if they are
    not the same size."""
    bx, by = x.read_bytes()[54:], y.read_bytes()[54:]
    if len(bx) != len(by) or not bx:
        return None
    sx, sy = bx[::97], by[::97]
    return round(sum(abs(p - q) for p, q in zip(sx, sy)) / len(sx), 1)


def frame_diff(a_dir, b_dir, name):
    """The numbered captures, the first few seconds, pairwise by index."""
    a = sorted(Path(a_dir).glob(f"{name}[0-9]*.bmp"))
    b = sorted(Path(b_dir).glob(f"{name}[0-9]*.bmp"))
    return [bmp_diff(x, y) for x, y in zip(a, b)]


def late_frame_diff(a_dir, b_dir, name):
    """The rolling captures, where each run ended up (<name>_s<swap>.bmp).

    The two sides do not present the same swap at the same moment, so a late
    frame of the change is held against every late frame of the base and its
    nearest is what counts. Large everywhere means the runs ended in
    different places, or that the place is drawn differently: look at them."""
    a = sorted(Path(a_dir).glob(f"{name}_s*.bmp"))
    b = sorted(Path(b_dir).glob(f"{name}_s*.bmp"))
    out = []
    for y in b:
        d = [v for v in (bmp_diff(x, y) for x in a) if v is not None]
        out.append(min(d) if d else None)
    return out


# ── main ───────────────────────────────────────────────────────────────────

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("change", help="branch, tag or commit to test")
    ap.add_argument("--base", default="origin/main", help="what to compare against")
    ap.add_argument("--titles", default=",".join(DEFAULT_TITLES))
    ap.add_argument("--seconds", type=int, default=70)
    ap.add_argument("--route", action="append", default=[], metavar="TITLE=SEQ",
                    help="the driven run's RECOMP_INPUT_SEQ for one title, in place of "
                         "the same start and A presses for all; repeat per title, and "
                         "make --seconds long enough for it")
    ap.add_argument("--force-lift", action="store_true",
                    help="full lift on both sides, ignoring the stamps")
    ap.add_argument("--no-run", action="store_true", help="lift and build only")
    ap.add_argument("--jobs", type=int, default=None,
                    help="titles run at once (default: all of them on Windows, "
                         "one at a time elsewhere)")
    ap.add_argument("--build-prefix", default="",
                    help="a command each configure and build runs under, e.g. "
                         "'nice' or a build-slot script; split like a shell")
    ap.add_argument("--keep-saves", action="store_true",
                    help="keep every run's save folder (default: only those of a title "
                         "that crashed, drew nothing or came out worse)")
    ap.add_argument("--run-lock", metavar="DIR",
                    help="a lock directory each run holds (mkdir), so only one "
                         "game runs at a time on this machine")
    args = ap.parse_args()
    prefix = shlex.split(args.build_prefix)
    jobs = args.jobs or None

    check_nobody_playing(args.run_lock,
                         "A title is running -- someone is playing. Not starting.")
    wanted = [n.strip() for n in args.titles.split(",") if n.strip()]
    titles = cm.discover(wanted)
    for t in titles:                       # game data lives in the main checkout
        t["game_dir"] = GAMES / t["game"] if t["game"] else None
    titles = [t for t in titles if t["game_dir"] and t["game_dir"].is_dir()]
    routes = dict(r.split("=", 1) for r in args.route)
    unknown = sorted(set(routes) - {t["name"] for t in titles})
    if unknown:
        sys.exit(f"--route names a title that is not being run: {', '.join(unknown)}")
    for t in titles:
        t["route"] = routes.get(t["name"])
    missing = sorted(set(wanted) - {t["name"] for t in titles})
    if missing:
        log(f"skipped (no project or no game folder): {', '.join(missing)}")
    if not titles:
        sys.exit("no titles to run")

    sides, shas = {}, {}
    for side, ref in (("base", args.base), ("change", args.change)):
        sides[side], shas[side] = move_worktree(side, ref)
        log(f"{side}: {ref} at {shas[side][:9]}")
    changed = git("diff", "--name-only", shas["base"], shas["change"])
    log(f"{len(changed.splitlines())} files differ between the sides")

    timings = {}
    # Titles a side could not lift or build, with the log that says why. They
    # are not run: there is no executable, or a stale one from another commit,
    # and a run of either compares nothing. The pass used to carry on, find no
    # frames on either side, and report that no title was worse.
    unbuilt = {}
    for t in titles:
        for side in SIDES:
            wt, sha = sides[side], shas[side]
            stage = start_stage(wt, sha, t["name"], args.force_lift)
            lt = 0.0
            if stage:
                rc, lt = lift(wt, sha, t, stage)
                if rc:
                    log(f"{side} {t['name']}: lift from {stage} FAILED "
                        f"(see {work_dir(wt, t['name']) / 'lift.log'})")
                    unbuilt.setdefault(t["name"], []).append(
                        f"{side} lift ({work_dir(wt, t['name']) / 'lift.log'})")
                    continue
            rc, bt = build(wt, t["name"], prefix)
            timings[(side, t["name"])] = (stage, lt, bt, rc)
            log(f"{side} {t['name']}: lift {'from ' + stage if stage else 'none'}"
                f" {lt:.0f}s, build {bt:.0f}s{' FAILED' if rc else ''}")
            if rc:
                unbuilt.setdefault(t["name"], []).append(
                    f"{side} build ({work_dir(wt, t['name']) / 'build.log'})")
    not_built = "; ".join(f"{n}: {', '.join(w)}" for n, w in unbuilt.items())
    if args.no_run:
        if unbuilt:
            sys.exit("not built: " + not_built)
        return
    titles = [t for t in titles if t["name"] not in unbuilt]
    if not titles:
        sys.exit("nothing to run, not built: " + not_built)

    check_nobody_playing(args.run_lock,
                         "A title started while building -- someone is playing. Not running.")
    out_root = REGRESS / "runs" / time.strftime("%Y%m%d-%H%M%S")
    out_root.mkdir(parents=True)
    for t in titles:
        ensure_mirror(t["game_dir"])
    log(f"running {len(titles)} titles x 4 runs into {out_root}")
    t0 = time.time()
    results = {}
    if jobs is None:
        jobs = len(titles) if os.name == "nt" else 1
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
        for name, res in ex.map(lambda t: run_title_chain(t, sides, args.seconds, out_root,
                                                          args.run_lock),
                                titles):
            results[name] = res
    log(f"runs took {time.time() - t0:.0f}s")

    lines = [f"# Regression: {args.change} ({shas['change'][:9]}) vs {args.base} "
             f"({shas['base'][:9]})", "",
             "| title | mode | side | verdict | swaps | fps | draws | skipped | lit | motion | "
             "crashed | unresolved | audio |",
             "|---|---|---|---|---|---|---|---|---|---|---|---|---|"]
    worse = []
    # Runs in which neither side presented a frame. That is not "no worse":
    # nothing was compared, and the base being broken already is itself the
    # finding (BLiNX on Windows, Oct 2026: both sides hung before their first
    # frame, and the pass read as clean).
    blind = []
    for name, res in results.items():
        for mode in ("driven", "idle"):
            b, c = res[("base", mode)], res[("change", mode)]
            if not b["swaps"] and not c["swaps"]:
                blind.append(f"{name} {mode}")
            for side, s in (("base", b), ("change", c)):
                lines.append(f"| {name} | {mode} | {side} | {s['verdict']} | {s['swaps']} | "
                             f"{s['fps']} | {s['draws']} | {s['draws_skipped']} | {s['lit']} | "
                             f"{s['motion']} | "
                             f"{'yes ' + str(s['exit']) if s['crashed'] else 'no'} | "
                             f"{' '.join(s['unresolved']) or '-'} | "
                             f"{cm.audio_cell(s.get('audio'))} |")
                if not s["saves_isolated"]:
                    log(f"WARNING {name} {side} {mode}: no [PATH] line naming its own save "
                        f"dir -- this build may have used the player's saves")
            why = worse_reasons(b, c)
            if why:
                worse.append(f"{name} {mode} ({', '.join(why)})")
    lines += ["", "Frame difference by capture index (mean |diff| 0-255; timing shifts "
              "show as isolated spikes, a rendering change as a run of them):", ""]
    for name, res in results.items():
        for mode in ("driven", "idle"):
            d = frame_diff(res[("base", mode)]["frames"], res[("change", mode)]["frames"], name)
            lines.append(f"- {name} {mode}: {' '.join('-' if x is None else str(x) for x in d)}")
    lines += ["", "The last frames of each run, each against the nearest of the base's (large "
              "throughout: the runs ended in different places, or it is drawn differently):", ""]
    for name, res in results.items():
        for mode in ("driven", "idle"):
            d = late_frame_diff(res[("base", mode)]["frames"], res[("change", mode)]["frames"],
                                name)
            lines.append(f"- {name} {mode}: {' '.join('-' if x is None else str(x) for x in d)}")
    lines += ["", "Build: " + ", ".join(
        f"{s} {n} {'from ' + st if st else 'no lift'} {lt:.0f}+{bt:.0f}s"
        for (s, n), (st, lt, bt, _rc) in timings.items())]
    compared = len(results) * 2 - len(blind)
    if worse:
        lines += ["", "**Worse on:** " + "; ".join(worse)]
    elif compared:
        lines += ["", f"No title is worse on crashes, verdict, unresolved calls, skipped "
                      f"draws, frame rate or audio in the {compared} comparison(s) that drew "
                      f"frames (one run per side and mode cannot see an intermittent fault)."]
    if blind:
        lines += ["", "**Not compared, no frames on either side:** " + ", ".join(blind) +
                  ". The base does not draw either, so this pass says nothing about them."]
    if unbuilt:
        lines += ["", "**Not compared, not built:** " + not_built]
    keep = {n for n, res in results.items() if args.keep_saves or saves_worth_keeping(res)}
    if keep:
        lines += ["", f"Saves kept in {out_root / 'saves'}: " + ", ".join(sorted(keep))]
    report = "\n".join(lines)
    (out_root / "report.md").write_text(report, encoding="utf-8")
    (out_root / "results.json").write_text(json.dumps(
        {n: {f"{k[0]}-{k[1]}": v for k, v in r.items()} for n, r in results.items()},
        indent=1, default=str), encoding="utf-8")
    print(report)
    for d in delete_saves(results, out_root, keep):
        log(f"WARNING could not delete the test saves in {d}")
    # A pass that could not compare everything it was asked to has not passed.
    if worse or blind or unbuilt:
        sys.exit(1)


if __name__ == "__main__":
    main()
