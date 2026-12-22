"""The stand-in scorer against the engine's own plain scorer, on the same inputs through the real engine module.

The stand-in is `score` in core/src/score.rs written again in Python, so every figure it gives must be the engine's.
The engine works in 32-bit floats, so ratios are compared to a relative 1e-6."""

import random

import pytest

from app.scoring import WINDOW_MS, StandInScorer

core = pytest.importorskip("melophos_core", reason="the engine's wheel is built from core/python")

pytestmark = pytest.mark.no_clean  # nothing here touches the database


def both(expected, played, window_ms=WINDOW_MS):
    mine = StandInScorer(window_ms).score(expected, played)
    theirs = core.score(expected, played, window_ms)
    return mine, theirs


def assert_same(expected, played, window_ms=WINDOW_MS):
    mine, theirs = both(expected, played, window_ms)
    case = (expected, played, window_ms)
    assert (mine.hits, mine.misses, mine.wrong) == (theirs.hits, theirs.misses, theirs.wrong), case
    assert mine.accuracy == pytest.approx(theirs.accuracy, rel=1e-6), case
    if theirs.mean_timing_error_ms is None:
        assert mine.mean_timing_error_ms is None, case
    else:
        assert mine.mean_timing_error_ms == pytest.approx(theirs.mean_timing_error_ms, rel=1e-6), case


CASES = {
    "an empty piece with nothing pressed": ([], []),
    "an empty piece with presses": ([], [(0, 60), (10, 61)]),
    "nothing pressed": ([(0, 60), (500, 62)], []),
    "every note right": ([(0, 60), (500, 62), (1000, 64)], [(0, 60), (500, 62), (1000, 64)]),
    "a wrong pitch and a late press": ([(0, 60), (500, 62), (1000, 64)], [(30, 60), (520, 63), (1090, 64)]),
    "every key pressed at every note": (
        [(i * 500, 60 + i) for i in range(4)],
        [(i * 500, n) for i in range(4) for n in range(48, 84)],
    ),
    "one press for two notes": ([(0, 60), (50, 60)], [(25, 60)]),
    "equally close on both sides, the earlier wins": ([(100, 60), (200, 60)], [(50, 60), (150, 60)]),
    "two presses at the same time": ([(0, 60), (10, 60)], [(5, 60), (5, 60)]),
    "the edge of the window": ([(0, 60), (1000, 60)], [(150, 60), (1151, 60)]),
    "expected notes out of time order": ([(1000, 60), (0, 60)], [(980, 60), (40, 60)]),
    "a press nearer the second note": ([(0, 60), (200, 60)], [(120, 60)]),
    # the notes are taken in the order given, not in time order: sorting them gives a timing error of 60, not 40
    "an earlier note given second": ([(100, 60), (0, 60)], [(60, 60)]),
    # 200 ms early is outside the window on either side of the note
    "an early press past the window": ([(1000, 60)], [(800, 60)]),
}


@pytest.mark.parametrize(("expected", "played"), list(CASES.values()), ids=list(CASES))
def test_the_stand_in_gives_the_engines_figures(expected, played):
    assert_same(expected, played)


def test_an_empty_piece_scores_one_in_both():
    mine, theirs = both([], [])
    assert mine.accuracy == theirs.accuracy == 1.0


def test_mashing_every_key_cannot_score_full_marks_in_either():
    expected, played = CASES["every key pressed at every note"]
    mine, theirs = both(expected, played)
    assert mine.hits == len(expected) and mine.accuracy < 0.05
    assert mine.accuracy == pytest.approx(theirs.accuracy, rel=1e-6)


@pytest.mark.parametrize("window_ms", [0, 40, WINDOW_MS, 400])
def test_random_performances_agree(window_ms):
    rng = random.Random(f"parity-{window_ms}")
    for _ in range(300):
        expected = [(rng.randrange(0, 4000, 10), rng.randrange(58, 66)) for _ in range(rng.randrange(0, 25))]
        played = [(rng.randrange(0, 4000, 5), rng.randrange(58, 66)) for _ in range(rng.randrange(0, 30))]
        assert_same(expected, played, window_ms)
