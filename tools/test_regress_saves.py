"""scripts/regress.py deletes the saves its runs made, and only those."""

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "scripts"))
import regress  # noqa: E402


def make_title(out_root, name, **change):
    """Four clean runs of a title, each with a save folder on disk; `change`
    alters the change's driven run."""
    res = {}
    for side in regress.SIDES:
        for mode in ("driven", "idle"):
            d = out_root / "saves" / f"{side}-{mode}-{name}-120000"
            d.mkdir(parents=True)
            (d / "Partition1.img").write_bytes(b"x")
            res[(side, mode)] = {
                "crashed": False, "verdict": "renders", "swaps": 100, "fps": 60.0,
                "draws": 1000, "draws_skipped": 0, "unresolved": [], "audio": None,
                "saves_isolated": True, "save_dir": str(d)}
    res[("change", "driven")].update(change)
    return res


def test_a_clean_title_keeps_nothing(tmp_path):
    assert not regress.saves_worth_keeping(make_title(tmp_path, "a"))


@pytest.mark.parametrize("change", [
    {"crashed": True}, {"swaps": 0}, {"fps": 30.0}, {"saves_isolated": False},
    {"unresolved": ["0x00012345"]}])
def test_a_title_that_went_wrong_keeps_its_saves(tmp_path, change):
    assert regress.saves_worth_keeping(make_title(tmp_path, "a", **change))


def test_a_crash_of_the_base_keeps_them_too(tmp_path):
    res = make_title(tmp_path, "a")
    res[("base", "idle")]["crashed"] = True
    assert regress.saves_worth_keeping(res)


def test_only_the_titles_not_kept_are_deleted(tmp_path):
    results = {"good": make_title(tmp_path, "good"), "bad": make_title(tmp_path, "bad")}
    assert regress.delete_saves(results, tmp_path, {"bad"}) == []
    left = sorted(p.name for p in (tmp_path / "saves").iterdir())
    assert len(left) == 4 and all("-bad-" in n for n in left)


def test_the_empty_folder_goes_and_the_rest_of_the_run_stays(tmp_path):
    (tmp_path / "report.md").write_text("r")
    assert regress.delete_saves({"a": make_title(tmp_path, "a")}, tmp_path, set()) == []
    assert [p.name for p in tmp_path.iterdir()] == ["report.md"]


def test_a_folder_outside_the_pass_is_never_deleted(tmp_path):
    out_root, other = tmp_path / "run", tmp_path / "player"
    other.mkdir()
    res = make_title(out_root, "a")
    res[("base", "idle")]["save_dir"] = str(other)
    assert regress.delete_saves({"a": res}, out_root, set()) == [str(other.resolve())]
    assert other.is_dir()
