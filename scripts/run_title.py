"""Run one title unattended: muted, behind other windows, scripted input,
against a mirror of its game folder so nothing it saves lands in the player's copy.

    py -3 scripts/run_title.py blinx --seconds 120 --tag boot --dump 300
    py -3 scripts/run_title.py blinx --seq "20000:start,25000:a" --tag menu -- RECOMP_FPS=5

Everything goes in games/_pipeline/<title>/runs/<tag>/: run.log (stdout and
stderr), frames/ (frame dumps, with --dump N every N swaps, and sheet.png, all
of them on one page, when Pillow is installed), saves/ (RECOMP_SAVE_DIR). The
mirror is games/_pipeline/<title>/mirror/: a junction to each folder of the
game, hard links to its loose files, and empty UDATA and TDATA. The toolkit
maps Partition1 (E:) to the game folder, so RECOMP_SAVE_DIR alone does not
protect UDATA saves: the mirror does. Without --keep-saves both are reset, so
every run is a first boot.

Extra NAME=VALUE arguments after -- are added to the environment. The last line
printed is always "RUN_DONE ..."; wait for it before reading run.log. The line
before it says what the log holds that a glance at the frames can miss: draws
that were skipped, calls that went nowhere, a crash.

Windows only (junctions, tasklist). scripts/regress.py compares two commits;
this is the loop for bringing one title up.
"""

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
ROOT = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
import compat_matrix as cm  # noqa: E402  (discover)

# A script that presses nothing for an hour. A connected pad is read by a
# background window too, and must never drive an unattended run: a script owns
# the pad. (One unscripted run walked a menu by itself and cleared the bindings.)
IDLE_SEQ = "3600000:back:1"

SAVE_DIRS = ("UDATA", "TDATA")


def is_link(p):
    return p.is_symlink() or (hasattr(os.path, "isjunction") and os.path.isjunction(p))


def make_mirror(game, mirror, keep_saves):
    mirror.mkdir(parents=True, exist_ok=True)
    for item in game.iterdir():
        if item.name.upper() in SAVE_DIRS:
            continue
        dst = mirror / item.name
        if dst.exists() or is_link(dst):
            continue
        if item.is_dir():
            subprocess.run(["cmd", "/c", "mklink", "/J", str(dst), str(item.resolve())],
                           check=True, stdout=subprocess.DEVNULL)
        else:
            try:
                os.link(item.resolve(), dst)
            except OSError:
                shutil.copy2(item, dst)
    if keep_saves:
        return
    for name in SAVE_DIRS:
        p = mirror / name
        # Real folders in the mirror only: never delete through a junction.
        if p.is_dir() and not is_link(p):
            shutil.rmtree(p)
        p.mkdir(exist_ok=True)


def contact_sheet(frames, columns=6, width=320):
    """Every dumped frame on one page, in order, each named. None without Pillow."""
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        return None
    shots = sorted(frames.glob("*.bmp"), key=lambda p: p.stat().st_mtime)
    if not shots:
        return None
    if len(shots) > 60:
        shots = [shots[i * len(shots) // 60] for i in range(60)]
    height = width * 3 // 4 + 14
    rows = (len(shots) + columns - 1) // columns
    sheet = Image.new("RGB", (columns * width, rows * height))
    draw = ImageDraw.Draw(sheet)
    for n, shot in enumerate(shots):
        x, y = n % columns * width, n // columns * height
        with Image.open(shot) as im:
            sheet.paste(im.convert("RGB").resize((width, width * 3 // 4)), (x, y + 14))
        draw.text((x + 2, y + 1), shot.stem, fill=(255, 255, 0))
    out = frames / "sheet.png"
    sheet.save(out)
    return out


def already_running(exe):
    out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {exe.name}"],
                         capture_output=True, text=True).stdout
    return exe.name.lower() in out.lower()


def problems(text, code, seconds):
    s = cm.summarise(text, code, seconds)
    found = []
    if s["draws_skipped"]:
        found.append(f"{s['draws_skipped']} draws SKIPPED ({s['draws']} drawn): "
                     "something is missing from the picture")
    if s["icalls"]:
        found.append(f"{s['icalls']} unresolved call target(s)")
    if s["crashed"] or "[CRASH" in text:
        found.append("a crash")
    return "PROBLEMS: " + ("; ".join(found) or f"none in the log ({s['draws']} draws)")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("title", help="a project under titles/")
    ap.add_argument("--seconds", type=float, default=90)
    ap.add_argument("--tag", default=time.strftime("run-%H%M%S"))
    ap.add_argument("--seq", default=IDLE_SEQ, help="RECOMP_INPUT_SEQ")
    ap.add_argument("--dump", type=int, default=0,
                    help="dump a frame every N swaps (RECOMP_HLE_D3D8_DUMP)")
    ap.add_argument("--keep-saves", action="store_true",
                    help="keep the mirror's UDATA/TDATA from the run before")
    ap.add_argument("--exe", help="default: the title's Release build")
    ap.add_argument("env", nargs="*", help="NAME=VALUE after --")
    args = ap.parse_args()

    t = next(iter(cm.discover([args.title])), None)
    if t is None or t["game_dir"] is None or not t["game_dir"].is_dir():
        print(f"RUN_DONE not-started: no title {args.title}, or its game folder is missing")
        return 1
    work = ROOT / "games" / "_pipeline" / args.title
    exe = Path(args.exe) if args.exe else \
        ROOT / "titles" / args.title / "build" / "Release" / f"{args.title}_recomp.exe"
    if not exe.is_file():
        print(f"RUN_DONE not-started: {exe} is not built")
        return 1
    if already_running(exe):
        # A second copy can fail to open archives the first holds unshared, and
        # may be the player's own session.
        print(f"RUN_DONE not-started: {exe.name} is already running")
        return 1

    mirror = work / "mirror"
    make_mirror(t["game_dir"], mirror, args.keep_saves)
    out = work / "runs" / args.tag
    if out.exists():
        shutil.rmtree(out)
    (out / "saves").mkdir(parents=True)

    # Settings of its own: the player's files hold what they chose for playing,
    # and a build that finds none writes one that outlives it. The shader cache
    # beside them is kept from run to run.
    user = work / "user"
    shutil.rmtree(user / "titles", ignore_errors=True)
    user.mkdir(parents=True, exist_ok=True)

    env = dict(os.environ)
    env.update({
        "RECOMP_MUTE": "1",
        "RECOMP_WINDOW_BACKGROUND": "1",
        "RECOMP_GAME_DIR": str(mirror),
        "RECOMP_SAVE_DIR": str(out / "saves"),
        "RECOMP_USER_DIR": str(user),
        "RECOMP_INPUT_SEQ": args.seq,
    })
    if args.dump:
        (out / "frames").mkdir()
        env.update({
            "RECOMP_HLE_D3D8_DUMP": str(out / "frames" / "f"),
            "RECOMP_HLE_D3D8_DUMP_EVERY": str(args.dump),
            "RECOMP_HLE_D3D8_DUMP_MINDRAWS": "1",
            "RECOMP_HLE_D3D8_DUMP_MAX": "400",
        })
    for kv in args.env:
        k, _, v = kv.partition("=")
        if k in ("RECOMP_MUTE", "RECOMP_WINDOW_BACKGROUND") and v != "1":
            print(f"refusing {k}={v}: unattended runs are always muted and in the background")
            continue
        env[k] = v

    log = out / "run.log"
    start = time.time()
    with open(log, "wb") as f:
        cm.keep_awake()
        p = subprocess.Popen([str(exe)], cwd=str(exe.parent), env=env,
                             stdout=f, stderr=subprocess.STDOUT)
        try:
            code = p.wait(timeout=args.seconds)
            how = "exited"
        except subprocess.TimeoutExpired:
            p.kill()
            code = p.wait()
            how = "killed at the time limit"
    if args.dump:
        sheet = contact_sheet(out / "frames")
        if sheet:
            print(sheet)
    print(problems(log.read_text(errors="replace"), code if how == "exited" else 0, args.seconds))
    print(f"RUN_DONE {how} code={code} after {time.time() - start:.0f}s log={log}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
