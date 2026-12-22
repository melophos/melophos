"""Prototype: read the notes of a falling-note tutorial video (issue 31).

Needs the optional `video` extra (`pip install -e ".[video]"`), which is not in the server image or its lock file.
Its packages are pinned with hashes in requirements-video.lock.
Nothing in the server calls this yet and there is no upload route for video. It has only been measured on synthetic
videos drawn by the tests from known MIDI: real tutorial videos (other renderers, camera footage, overlays, hands over
the keys) are untested.

How it reads a video:

1. The keyboard strip is found in the median of up to 31 frames spread across the video, so keys lit for a moment do
   not hide it. Its rows are the longest run of rows in which more than 35% of the pixels look like white keys:
   brightness over 170 and saturation under 60, both out of 255.
2. White keys are the bright runs along a line near the bottom of the strip, black keys the dark runs along a line
   near the top. 52 white keys is an 88-key keyboard from A0. Any other count up to 52 is taken to start on a C,
   placed so the middle of the keyboard is near middle C. More than 52 white keys is refused, as is a count that
   would put keys outside A0 to C8. Each key is read at one small patch: low on a white key, high on a black.
3. A key is lit when its patch is strongly coloured. Every lit patch's hue is collected and split into two groups.
   The group whose notes are lower is the left hand. With one colour only, the notes are one hand.
4. A note is a run of frames in which a key stays lit in the same hand colour. It starts at its first lit frame and
   ends at the first frame in which it is not lit.

Before any route calls this: OpenCV decodes the video inside the calling process. read_video decodes every frame
twice and holds up to 31 full frames at once, on top of what the decoder itself needs, so a short file at a high
resolution can take more than a gigabyte (docs/song-import.md has the measured figures). read_video holds FFmpeg to
local files in the MP4 family and refuses a video with more than max_frames frames, frames larger than max_pixels,
more than two hours of frames or more than 50 000 notes, instead of reading only its start. A route must still
check the file before decoding anything and run the decoder in a separate process with memory, CPU and time
limits, no network, an empty environment and only the one uploaded file visible.
"""

import importlib
import math
import os
from collections.abc import Iterable, Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

WHITE_IN_OCTAVE = (0, 2, 4, 5, 7, 9, 11)
HAS_BLACK_AFTER = {0, 2, 5, 7, 9}  # C, D, F, G and A have a black key above them
PIANO = (21, 108)  # A0 to C8
MOST_WHITE_KEYS = 52  # an 88-key piano
LIT_SATURATION = 90
LIT_VALUE = 70
SAMPLE_FRAMES = 31
# the same output limits as an uploaded MIDI file (app/midi.py), since a video's notes become a song the same way
MAX_NOTES = 50_000
MAX_DURATION_MS = 2 * 60 * 60 * 1000
MAX_PIXELS = 1920 * 1080
# FFmpeg picks the format from the content, not the name, so a text playlist or concat script named .mp4 would make
# it open other files. Only local files and the MP4 family of formats are allowed
CAPTURE_OPTIONS = "protocol_whitelist;file|format_whitelist;mov,mp4"


def _modules() -> tuple[Any, Any]:
    try:
        return importlib.import_module("cv2"), importlib.import_module("numpy")
    except ImportError as error:
        raise RuntimeError('video import needs the optional extra: pip install -e ".[video]"') from error


@dataclass(frozen=True)
class Key:
    note: int
    x: int
    y: int
    black: bool


@dataclass(frozen=True)
class Keyboard:
    top: int
    bottom: int
    left: int
    right: int
    keys: list[Key]

    @property
    def lowest(self) -> int:
        return min(k.note for k in self.keys)

    @property
    def highest(self) -> int:
        return max(k.note for k in self.keys)


@dataclass(frozen=True)
class VideoNote:
    t_ms: int
    dur_ms: int
    note: int
    hand: str


@dataclass
class Accuracy:
    reference: int
    detected: int
    matched: int
    hands_right: int
    ends_right: int = 0
    onset_errors_ms: list[int] = field(default_factory=list)
    end_errors_ms: list[int] = field(default_factory=list)

    @property
    def precision(self) -> float:
        return self.matched / self.detected if self.detected else 0.0

    @property
    def recall(self) -> float:
        return self.matched / self.reference if self.reference else 0.0

    @property
    def f1(self) -> float:
        p, r = self.precision, self.recall
        return 2 * p * r / (p + r) if p + r else 0.0

    @property
    def hand_accuracy(self) -> float:
        return self.hands_right / self.matched if self.matched else 0.0

    @property
    def end_accuracy(self) -> float:
        return self.ends_right / self.matched if self.matched else 0.0

    def summary(self) -> str:
        return (
            f"reference {self.reference}, detected {self.detected}, matched {self.matched},"
            f" precision {self.precision:.3f}, recall {self.recall:.3f}, F1 {self.f1:.3f},"
            f" hand accuracy {self.hand_accuracy:.3f}, end accuracy {self.end_accuracy:.3f},"
            f" largest onset error {max(self.onset_errors_ms, default=0)} ms,"
            f" largest end error {max(self.end_errors_ms, default=0)} ms"
        )


def _runs(mask: Any) -> list[tuple[int, int]]:
    """Start and end (exclusive) of each run of True in a 1-D boolean array."""
    _, np = _modules()
    padded = np.concatenate(([False], mask, [False]))
    edges = np.flatnonzero(padded[1:] != padded[:-1])
    return [(int(a), int(b)) for a, b in zip(edges[::2], edges[1::2], strict=True)]


def _white_mask(cv2: Any, frame: Any) -> Any:
    hsv = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV)
    return (hsv[:, :, 2] > 170) & (hsv[:, :, 1] < 60)


def detect_keyboard(frame: Any) -> Keyboard:
    """Find the keyboard strip in a BGR frame with few or no keys lit."""
    cv2, np = _modules()
    height, width = frame.shape[:2]
    white = _white_mask(cv2, frame)
    rows = white.mean(axis=1) > 0.35
    runs = [r for r in _runs(rows) if r[1] - r[0] >= max(8, height // 40)]
    if not runs:
        raise ValueError("no keyboard found in the frame")
    top, bottom = max(runs, key=lambda r: r[1] - r[0])
    strip = bottom - top
    low_row = top + int(strip * 0.85)
    band = white[max(top, low_row - 2) : min(bottom, low_row + 3)].mean(axis=0) > 0.5
    whites = [r for r in _runs(band) if r[1] - r[0] >= 3]
    count = len(whites)
    if count < 7:
        raise ValueError("the keyboard strip has too few white keys to read")
    if count > MOST_WHITE_KEYS:
        raise ValueError(f"the strip has {count} white keys, more white keys than a piano has")
    left, right = whites[0][0], whites[-1][1]
    grey = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
    high_row = top + int(strip * 0.3)
    dark = grey[max(top, high_row - 2) : high_row + 3, :].mean(axis=0) < 80
    dark[:left] = False
    dark[right:] = False
    blacks = [(a + b) / 2 for a, b in _runs(dark) if b - a >= 2]
    if count == MOST_WHITE_KEYS:
        first_white_note = PIANO[0]
    else:
        octaves_below = (count // 7) // 2
        first_white_note = 60 - 12 * octaves_below
    white_notes = _white_notes(first_white_note, count)
    if white_notes[0] < PIANO[0] or white_notes[-1] > PIANO[1]:
        raise ValueError(
            f"{count} white keys from a C would be notes {white_notes[0]} to {white_notes[-1]},"
            f" outside a piano's {PIANO[0]} to {PIANO[1]}"
        )
    keys = [
        Key(note, int((a + b) / 2), low_row, False) for note, (a, b) in zip(white_notes, whites, strict=True)
    ]
    for i in range(count - 1):
        note = white_notes[i]
        if note % 12 in HAS_BLACK_AFTER:
            boundary = (whites[i][1] + whites[i + 1][0]) / 2
            near = min(blacks, key=lambda c: abs(c - boundary), default=None)
            half_white = (whites[i][1] - whites[i][0]) / 2
            x = near if near is not None and abs(near - boundary) < half_white else boundary
            keys.append(Key(note + 1, int(x), high_row, True))
    keys.sort(key=lambda k: k.note)
    return Keyboard(top, bottom, int(left), int(right), keys)


def _white_notes(first: int, count: int) -> list[int]:
    notes: list[int] = []
    note = first
    while len(notes) < count:
        if note % 12 in WHITE_IN_OCTAVE:
            notes.append(note)
        note += 1
    return notes


def _patches(keyboard: Keyboard, height: int, width: int) -> tuple[Any, Any]:
    """Row and column indices of the 5 by 3 patch read on every key, so a frame is read in one array lookup."""
    _, np = _modules()
    dy, dx = np.meshgrid(np.arange(-2, 3), np.arange(-1, 2), indexing="ij")
    ys = np.clip(np.array([k.y for k in keyboard.keys])[:, None] + dy.ravel()[None, :], 0, height - 1)
    xs = np.clip(np.array([k.x for k in keyboard.keys])[:, None] + dx.ravel()[None, :], 0, width - 1)
    return ys, xs


def read_keys(frame: Any, keyboard: Keyboard, patches: tuple[Any, Any] | None = None) -> dict[int, float]:
    """The lit keys of one frame and the hue of each, in degrees."""
    cv2, np = _modules()
    hsv = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV)
    ys, xs = patches or _patches(keyboard, *frame.shape[:2])
    samples = hsv[ys, xs]  # keys by patch pixels by (hue, saturation, value)
    sat = np.median(samples[:, :, 1], axis=1)
    val = np.median(samples[:, :, 2], axis=1)
    angles = samples[:, :, 0].astype(float) * (2 * math.pi / 180)
    hues = np.degrees(np.arctan2(np.sin(angles).mean(axis=1), np.cos(angles).mean(axis=1))) % 360
    lit = (sat > LIT_SATURATION) & (val > LIT_VALUE)
    return {keyboard.keys[i].note: float(hues[i]) for i in np.flatnonzero(lit)}


def _two_colours(samples: list[tuple[float, int]]) -> tuple[float, float] | None:
    """Split hues into two groups (k-means on the colour circle). Returns the two centres or None for one colour."""
    if not samples:
        return None
    points = [(math.cos(math.radians(h)), math.sin(math.radians(h))) for h, _ in samples]
    hues = sorted(h for h, _ in samples)
    a, b = hues[0], hues[-1]
    for _ in range(20):
        groups: tuple[list[tuple[float, float]], list[tuple[float, float]]] = ([], [])
        for p in points:
            da = _angle(math.degrees(math.atan2(p[1], p[0])), a)
            db = _angle(math.degrees(math.atan2(p[1], p[0])), b)
            groups[0 if da <= db else 1].append(p)
        if not groups[0] or not groups[1]:
            return None
        a = math.degrees(math.atan2(sum(p[1] for p in groups[0]), sum(p[0] for p in groups[0]))) % 360
        b = math.degrees(math.atan2(sum(p[1] for p in groups[1]), sum(p[0] for p in groups[1]))) % 360
    # two shades of one colour are one hand, not two
    return (a, b) if _angle(a, b) >= 25 else None


def _angle(x: float, y: float) -> float:
    d = abs(x - y) % 360
    return min(d, 360 - d)


def notes_from_frames(frames: list[dict[int, float]], fps: float) -> list[VideoNote]:
    """Turn per-frame lit keys into notes with a hand each."""
    samples = [(hue, note) for lit in frames for note, hue in lit.items()]
    centres = _two_colours(samples)
    left_centre: float | None = None
    if centres is not None:
        pitch = {0: [], 1: []}  # type: dict[int, list[int]]
        for hue, note in samples:
            pitch[0 if _angle(hue, centres[0]) <= _angle(hue, centres[1]) else 1].append(note)
        mean = {g: sum(v) / len(v) for g, v in pitch.items() if v}
        left_centre = centres[0] if mean.get(0, 0) <= mean.get(1, 0) else centres[1]
    middle = sorted(n for _, n in samples)[len(samples) // 2] if samples else 60

    def hand_of(hue: float) -> int:
        if centres is None or left_centre is None:
            return 0
        other = centres[1] if left_centre == centres[0] else centres[0]
        return 1 if _angle(hue, left_centre) <= _angle(hue, other) else 2

    notes: list[VideoNote] = []
    open_runs: dict[int, tuple[int, int]] = {}  # note to (start frame, hand group)
    for index, lit in enumerate([*frames, {}]):
        for note in list(open_runs):
            start, group = open_runs[note]
            if note not in lit or hand_of(lit[note]) != group:
                del open_runs[note]
                notes.append(_note(note, start, index, group, fps, middle))
        for note, hue in lit.items():
            if note not in open_runs:
                open_runs[note] = (index, hand_of(hue))
        if len(notes) > MAX_NOTES:
            raise ValueError(f"the video has more than {MAX_NOTES} notes")
    notes.sort(key=lambda n: (n.t_ms, n.note))
    return notes


def _note(note: int, start: int, end: int, group: int, fps: float, middle: int) -> VideoNote:
    hand = {1: "left", 2: "right"}.get(group, "right" if middle >= 60 else "left")
    t = round(start * 1000 / fps)
    return VideoNote(t, max(1, round(end * 1000 / fps) - t), note, hand)


def sample_evenly(frames: Iterable[Any], keep: int = SAMPLE_FRAMES) -> tuple[Any, int]:
    """Up to `keep` frames spread evenly over a stream of unknown length as one array, with the stream's length.

    Every step-th frame is kept. When one more would not fit, every other kept frame is dropped and the step doubles,
    so no more than `keep` frames are held at any moment and counting the frames needs no pass of its own.
    """
    _, np = _modules()
    held: Any = None
    kept = 0
    step = 1
    count = 0
    for index, frame in enumerate(frames):
        count = index + 1
        if index % step:
            continue
        if held is None:
            held = np.empty((keep, *frame.shape), frame.dtype)
        if kept == keep:
            # moved down one frame at a time, so the kept frames are never copied as a whole
            for i in range(1, (keep + 1) // 2):
                held[i] = held[2 * i]
            kept = (keep + 1) // 2
            step *= 2
            if index % step:
                continue
        held[kept] = frame
        kept += 1
    return (None if held is None else held[:kept]), count


def _open(cv2: Any, path: Path) -> Any:
    """Open a video with FFmpeg held to local files in the MP4 family. OpenCV reads the options when it opens."""
    before = os.environ.get("OPENCV_FFMPEG_CAPTURE_OPTIONS")
    os.environ["OPENCV_FFMPEG_CAPTURE_OPTIONS"] = CAPTURE_OPTIONS
    try:
        return cv2.VideoCapture(str(path), cv2.CAP_FFMPEG)
    finally:
        if before is None:
            del os.environ["OPENCV_FFMPEG_CAPTURE_OPTIONS"]
        else:
            os.environ["OPENCV_FFMPEG_CAPTURE_OPTIONS"] = before


def read_video(
    path: Path, max_frames: int = 20 * 60 * 60, max_pixels: int = MAX_PIXELS
) -> tuple[Keyboard, list[VideoNote]]:
    """Read a whole video file in two passes. The first counts the frames and keeps up to 31 spread across the video.
    The keyboard is found in their median. The second reads the keys of every frame. A video with more than
    max_frames frames is refused, not cut short. So is one with frames of more than max_pixels."""
    cv2, np = _modules()
    fps = 30.0

    def too_big(width: float, height: float) -> None:
        if width * height > max_pixels:
            raise ValueError(
                f"the video is {int(width)} by {int(height)}, larger than {max_pixels} pixels a frame"
            )

    def frames() -> Iterator[Any]:
        nonlocal fps
        capture = _open(cv2, path)
        try:
            if not capture.isOpened():
                raise ValueError("the video could not be opened")
            fps = float(capture.get(cv2.CAP_PROP_FPS) or 30.0)
            too_big(capture.get(cv2.CAP_PROP_FRAME_WIDTH), capture.get(cv2.CAP_PROP_FRAME_HEIGHT))
            # one frame past the limit is enough to know the video is too long
            for index in range(max_frames + 1):
                ok, frame = capture.read()
                if not ok:
                    return
                if index * 1000 / fps >= MAX_DURATION_MS:
                    raise ValueError(f"the video is longer than {MAX_DURATION_MS // 3_600_000} hours")
                if index == 0:
                    # the container's header can claim a smaller picture than its frames decode to, so the first
                    # decoded frame is checked too, before sample_evenly sets aside room for 31 of them. OpenCV
                    # scales every later frame to the first one's size
                    too_big(frame.shape[1], frame.shape[0])
                yield frame
        finally:
            capture.release()

    held, total = sample_evenly(frames())
    if total == 0:
        raise ValueError("the video has no frames")
    if total > max_frames:
        raise ValueError(f"the video has more than {max_frames} frames")
    # taken in place, so the held frames are not copied again to find the median
    keyboard = detect_keyboard(np.median(held, axis=0, overwrite_input=True).astype(np.uint8))
    del held
    lit = []
    patches = None
    for frame in frames():
        if patches is None:
            patches = _patches(keyboard, *frame.shape[:2])
        lit.append(read_keys(frame, keyboard, patches))
    return keyboard, notes_from_frames(lit, fps)


def accuracy(
    detected: list[VideoNote],
    reference: list[VideoNote],
    onset_tolerance_ms: int = 50,
    end_tolerance_ms: int = 50,
) -> Accuracy:
    """Match each reference note to at most one detected note of the same pitch whose start is within the onset
    tolerance, as many as can be matched. Precision and recall count the matches. Hand accuracy and end accuracy are
    over the matched notes: an end is right when it is within the end tolerance of the reference note's end."""
    by_note: dict[int, list[VideoNote]] = {}
    for d in detected:
        by_note.setdefault(d.note, []).append(d)
    for found in by_note.values():
        found.sort(key=lambda d: d.t_ms)
    result = Accuracy(len(reference), len(detected), 0, 0)
    order = sorted(range(len(reference)), key=lambda i: (reference[i].note, reference[i].t_ms))
    next_free: dict[int, int] = {}
    pairs = []
    # each start can only pair with starts inside one window, so taking the earliest detection still free that is
    # not too early, reference by reference in time order, matches as many as any pairing can
    for i in order:
        r = reference[i]
        found = by_note.get(r.note, [])
        j = next_free.get(r.note, 0)
        while j < len(found) and found[j].t_ms < r.t_ms - onset_tolerance_ms:
            j += 1
        if j < len(found) and found[j].t_ms <= r.t_ms + onset_tolerance_ms:
            pairs.append((abs(found[j].t_ms - r.t_ms), i, r, found[j]))
            j += 1
        next_free[r.note] = j
    for gap, _, r, d in sorted(pairs, key=lambda p: (p[0], p[1])):
        end_gap = abs((d.t_ms + d.dur_ms) - (r.t_ms + r.dur_ms))
        result.matched += 1
        result.hands_right += r.hand == d.hand
        result.ends_right += end_gap <= end_tolerance_ms
        result.onset_errors_ms.append(gap)
        result.end_errors_ms.append(end_gap)
    return result
