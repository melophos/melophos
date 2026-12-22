"""The video import prototype, measured on synthetic tutorial videos drawn here from known MIDI.

Skipped unless the optional `video` extra is installed (`pip install -e ".[dev,video]"`). CI does not install it.
Real tutorial videos are untested: these videos are clean renders with flat colours and no hands or overlays.
"""

import struct
from dataclasses import dataclass

import pytest

cv2 = pytest.importorskip(
    "cv2", reason='the video prototype needs the optional extra: pip install -e ".[video]"'
)
np = pytest.importorskip("numpy")

import worker.video as video  # noqa: E402
from app.midi import parse  # noqa: E402
from worker.video import (  # noqa: E402
    MAX_DURATION_MS,
    MAX_NOTES,
    SAMPLE_FRAMES,
    VideoNote,
    accuracy,
    detect_keyboard,
    notes_from_frames,
    read_keys,
    read_video,
    sample_evenly,
)

from . import midi_writer as w  # noqa: E402

# nothing here reads or writes the database, so the shared clean-up of its tables is skipped
pytestmark = pytest.mark.no_clean

RIGHT = (60, 200, 70)  # green, in BGR
LEFT = (230, 140, 40)  # blue
WHITE_STEPS = (0, 2, 4, 5, 7, 9, 11)
BEAT = 480  # ticks in a beat, which lasts 500 ms at the reference piece's tempo

# after 32 beats of melody over a bass, a bar with the left hand above the right and then a bar with both hands in
# one range. A split by pitch alone gets most of these 16 notes wrong, so only the colours can get them right.
CROSSED = [
    *[(32 * BEAT + i * BEAT, 384, pitch, "left") for i, pitch in enumerate((67, 71, 74, 71))],
    *[(32 * BEAT + i * BEAT + 240, 192, pitch, "right") for i, pitch in enumerate((50, 53, 55, 53))],
    *[(36 * BEAT + i * BEAT, 384, pitch, "left") for i, pitch in enumerate((64, 60, 62, 59))],
    *[(36 * BEAT + i * BEAT + 240, 192, pitch, "right") for i, pitch in enumerate((57, 65, 55, 67))],
]
CROSSED_FROM_MS = 32 * 500


@dataclass
class Layout:
    width: int
    height: int
    top: int
    strip: int
    first_white: int  # the MIDI note of the lowest white key
    whites: int
    noise: float = 0.0  # standard deviation of the grain added to every frame, then a light blur


def white_notes(layout: Layout) -> list[int]:
    notes, n = [], layout.first_white
    while len(notes) < layout.whites:
        if n % 12 in WHITE_STEPS:
            notes.append(n)
        n += 1
    return notes


def key_boxes(layout: Layout) -> dict[int, tuple[int, int, int, int, bool]]:
    """Each note's rectangle (x0, x1, y0, y1) and whether it is black."""
    ww = layout.width / layout.whites
    y0, y1 = layout.top, layout.top + layout.strip
    boxes = {}
    whites = white_notes(layout)
    for i, note in enumerate(whites):
        boxes[note] = (round(i * ww), round((i + 1) * ww) - 2, y0, y1, False)
        if note % 12 in {0, 2, 5, 7, 9} and i + 1 < len(whites):
            centre = (i + 1) * ww
            half = ww * 0.29
            boxes[note + 1] = (
                round(centre - half),
                round(centre + half),
                y0,
                y0 + round(layout.strip * 0.62),
                True,
            )
    return boxes


# seven grain fields per frame size, made once and then cycled, so drawing a frame stays quick
GRAIN: dict[tuple[int, int, float], list] = {}


def render(layout: Layout, notes: list[VideoNote], t_ms: float) -> "np.ndarray":
    frame = np.full((layout.height, layout.width, 3), 28, np.uint8)
    boxes = key_boxes(layout)
    # falling bars above the keyboard, in the hand colours, as a tutorial shows the notes to come
    for n in notes:
        if n.note not in boxes or n.t_ms + n.dur_ms < t_ms or n.t_ms > t_ms + 3000:
            continue
        x0, x1, *_ = boxes[n.note]
        bottom = layout.top - int((n.t_ms - t_ms) / 3000 * layout.top)
        top = bottom - max(2, int(n.dur_ms / 3000 * layout.top))
        colour = tuple(int(c * 0.8) for c in (RIGHT if n.hand == "right" else LEFT))
        frame[max(0, top) : max(0, min(layout.top, bottom)), x0 + 1 : x1 - 1] = colour
    lit = {n.note: n.hand for n in notes if n.t_ms <= t_ms < n.t_ms + n.dur_ms}
    for note, (x0, x1, y0, y1, black) in boxes.items():
        if not black:
            frame[y0:y1, x0:x1] = (
                RIGHT if lit.get(note) == "right" else LEFT if note in lit else (236, 236, 236)
            )
            frame[y0:y1, x1 : x1 + 2] = (60, 60, 60)
    for note, (x0, x1, y0, y1, black) in boxes.items():
        if black:
            frame[y0:y1, x0:x1] = RIGHT if lit.get(note) == "right" else LEFT if note in lit else (18, 18, 18)
    if layout.noise:
        key = (layout.width, layout.height, layout.noise)
        if key not in GRAIN:
            GRAIN[key] = [
                np.random.default_rng(seed).normal(0, layout.noise, frame.shape) for seed in range(7)
            ]
        grain = GRAIN[key]
        noisy = frame + grain[int(t_ms) % len(grain)]
        frame = cv2.GaussianBlur(np.clip(noisy, 0, 255).astype(np.uint8), (3, 3), 0)
    return frame


def reference_notes() -> list[VideoNote]:
    """The notes of a known MIDI file with the hand each was written for: a right-hand melody over a left-hand bass
    for 32 beats, then the crossed bars."""
    melody = w.single_stream(seed=7, beats=32)
    hands = dict(melody.hands)
    ticks = [
        (round(n.t_ms * BEAT / 500), round(n.dur_ms * BEAT / 500), n.note) for n in parse(melody.data).notes
    ]
    for start, length, pitch, hand in CROSSED:
        ticks.append((start, length, pitch))
        hands[(start, pitch)] = hand
    song = parse(w.smf([w.track([(0, w.tempo(500_000))]), w.notes_track(sorted(ticks))]))
    return [
        VideoNote(n.t_ms, n.dur_ms, n.note, hands[(round(n.t_ms * BEAT / 500), n.note)]) for n in song.notes
    ]


def write_video(path, layout: Layout, notes: list[VideoNote], fps: int = 30) -> None:
    writer = cv2.VideoWriter(str(path), cv2.VideoWriter_fourcc(*"mp4v"), fps, (layout.width, layout.height))
    assert writer.isOpened()
    end = max(n.t_ms + n.dur_ms for n in notes) + 500
    for i in range(int(end * fps / 1000)):
        writer.write(render(layout, notes, i * 1000 / fps))
    writer.release()


def stripes(count: int, width: int = 1280, height: int = 360) -> "np.ndarray":
    """A white card with dark lines down it, which looks like a row of white keys with no black keys."""
    frame = np.full((height, width, 3), 28, np.uint8)
    pitch = width / count
    for i in range(count):
        frame[height // 2 :, round(i * pitch) : round((i + 1) * pitch) - 2] = 236
    return frame


LAYOUTS = {
    "88 keys, 1280x360, strip at the bottom": Layout(1280, 360, 270, 90, 21, 52),
    "61 keys, 960x300, strip higher up": Layout(960, 300, 170, 80, 36, 36),
    "88 keys, 1280x360, grain and blur": Layout(1280, 360, 270, 90, 21, 52, noise=14.0),
}


def test_the_keyboard_is_found_and_every_key_is_placed():
    for layout in LAYOUTS.values():
        frame = render(layout, [], 0)
        keyboard = detect_keyboard(frame)
        assert abs(keyboard.top - layout.top) <= 2 and abs(keyboard.bottom - (layout.top + layout.strip)) <= 2
        boxes = key_boxes(layout)
        assert {k.note for k in keyboard.keys} == set(boxes)
        for key in keyboard.keys:
            x0, x1, y0, y1, black = boxes[key.note]
            assert x0 <= key.x < x1 and y0 <= key.y < y1 and key.black == black, key


def test_a_frame_with_no_keyboard_is_refused():
    with pytest.raises(ValueError, match="no keyboard"):
        detect_keyboard(np.full((200, 400, 3), 28, np.uint8))


@pytest.mark.parametrize(
    ("count", "message"), [(72, "more white keys than a piano"), (51, "outside a piano")]
)
def test_a_striped_card_is_not_taken_for_a_keyboard(count, message):
    # 72 stripes cannot be a piano. 51 would be read from C1 and run past the top C
    with pytest.raises(ValueError, match=message):
        detect_keyboard(stripes(count))


def test_lit_keys_are_read_with_their_colour():
    layout = LAYOUTS["88 keys, 1280x360, strip at the bottom"]
    notes = [VideoNote(0, 1000, 40, "left"), VideoNote(0, 1000, 61, "right"), VideoNote(0, 1000, 72, "right")]
    keyboard = detect_keyboard(render(layout, [], 0))
    lit = read_keys(render(layout, notes, 500), keyboard)
    assert set(lit) == {40, 61, 72}
    assert abs(lit[61] - lit[72]) < 10 and abs(lit[40] - lit[72]) > 60


def test_a_note_lasts_from_its_first_lit_frame_to_the_first_frame_it_is_not_lit():
    blue, green = 220.0, 120.0
    frames = [{48: blue, 72: green}, {48: blue, 72: green}, {72: green}, {}, {72: green}]
    assert notes_from_frames(frames, fps=10) == [
        VideoNote(0, 200, 48, "left"),
        VideoNote(0, 300, 72, "right"),
        VideoNote(400, 100, 72, "right"),
    ]


def test_hands_come_from_the_colours_where_they_cross_and_share_a_range():
    # frames drawn and read in memory with no codec, so this check does not wait for the slow tests
    layout = LAYOUTS["61 keys, 960x300, strip higher up"]
    reference = reference_notes()
    keyboard = detect_keyboard(render(layout, [], 0))
    fps = 30
    end = max(n.t_ms + n.dur_ms for n in reference) + 500
    lit = [read_keys(render(layout, reference, i * 1000 / fps), keyboard) for i in range(end * fps // 1000)]
    detected = notes_from_frames(lit, fps)
    report = accuracy(detected, reference, onset_tolerance_ms=50, end_tolerance_ms=50)
    print(f"\nin memory: {report.summary()}")
    assert min(report.precision, report.recall, report.hand_accuracy, report.end_accuracy) >= 0.95, (
        report.summary()
    )
    crossed = accuracy(
        [d for d in detected if d.t_ms >= CROSSED_FROM_MS - 50],
        [r for r in reference if r.t_ms >= CROSSED_FROM_MS],
        onset_tolerance_ms=50,
        end_tolerance_ms=50,
    )
    assert (crossed.reference, crossed.matched, crossed.hand_accuracy) == (16, 16, 1.0), crossed.summary()


@pytest.mark.slow
@pytest.mark.parametrize("name", list(LAYOUTS))
def test_accuracy_on_a_synthetic_video_rendered_from_known_midi(tmp_path, name):
    layout = LAYOUTS[name]
    reference = reference_notes()
    path = tmp_path / "tutorial.mp4"
    write_video(path, layout, reference)
    keyboard, detected = read_video(path)
    assert (keyboard.lowest, len(keyboard.keys)) == ((21, 88) if layout.whites == 52 else (36, 61))
    report = accuracy(detected, reference, onset_tolerance_ms=50, end_tolerance_ms=50)
    print(f"\n{name}: {report.summary()}")
    assert min(report.precision, report.recall, report.hand_accuracy, report.end_accuracy) >= 0.95, (
        report.summary()
    )


def test_the_harness_counts_misses_and_extras():
    ref = [VideoNote(0, 100, 60, "right"), VideoNote(500, 100, 62, "right"), VideoNote(900, 100, 40, "left")]
    got = [
        VideoNote(20, 100, 60, "right"),
        VideoNote(900, 100, 40, "right"),
        VideoNote(300, 100, 70, "right"),
    ]
    report = accuracy(got, ref, onset_tolerance_ms=50)
    assert (report.matched, report.precision, report.recall, report.hand_accuracy) == (2, 2 / 3, 2 / 3, 0.5)
    assert report.onset_errors_ms == [0, 20]


def test_a_start_one_millisecond_past_the_tolerance_does_not_match():
    reference = [VideoNote(0, 400, 60, "right")]
    late = accuracy([VideoNote(51, 400, 60, "right")], reference, onset_tolerance_ms=50)
    on_the_line = accuracy([VideoNote(50, 400, 60, "right")], reference, onset_tolerance_ms=50)
    assert (late.matched, late.precision, late.recall) == (0, 0.0, 0.0)
    assert (on_the_line.matched, on_the_line.onset_errors_ms) == (1, [50])


def test_an_end_counts_as_right_only_within_the_end_tolerance():
    reference = [VideoNote(0, 400, 60, "right"), VideoNote(1000, 400, 62, "right")]
    detected = [VideoNote(0, 450, 60, "right"), VideoNote(1000, 349, 62, "right")]
    report = accuracy(detected, reference, onset_tolerance_ms=50, end_tolerance_ms=50)
    assert (report.matched, report.ends_right, report.end_accuracy) == (2, 1, 0.5)
    assert report.end_errors_ms == [50, 51]


@pytest.mark.parametrize("total", [1, 2, 30, 31, 32, 61, 62, 63, 493, 5000])
def test_at_most_31_frames_spread_over_the_whole_video_are_held(total):
    held, count = sample_evenly(np.full((1, 1, 1), i, np.int32) for i in range(total))
    picked = [int(frame[0, 0, 0]) for frame in held]
    step = picked[1] - picked[0] if len(picked) > 1 else 1
    assert (count, SAMPLE_FRAMES) == (total, 31)
    # evenly spaced from the first frame to within one step of the last
    assert picked == list(range(0, total, step))
    assert min(total, 16) <= len(picked) <= 31


def test_an_empty_stream_holds_nothing():
    assert sample_evenly(iter([])) == (None, 0)


def still_video(path, frames: int = 12) -> None:
    """A short MP4 of the 61-key keyboard with nothing lit."""
    layout = LAYOUTS["61 keys, 960x300, strip higher up"]
    writer = cv2.VideoWriter(str(path), cv2.VideoWriter_fourcc(*"mp4v"), 30, (layout.width, layout.height))
    for _ in range(frames):
        writer.write(render(layout, [], 0))
    writer.release()


def test_a_video_longer_than_max_frames_is_refused_not_cut_short(tmp_path):
    path = tmp_path / "short.mp4"
    still_video(path, frames=12)
    keyboard, notes = read_video(path, max_frames=12)
    assert (len(keyboard.keys), notes) == (61, [])
    with pytest.raises(ValueError, match="more than 11 frames"):
        read_video(path, max_frames=11)


def test_every_frame_is_decoded_twice_and_no_more(tmp_path, monkeypatch):
    path = tmp_path / "short.mp4"
    still_video(path, frames=12)
    decoded = []
    real = cv2.VideoCapture

    class Counting:
        """OpenCV's reader with a count of the frames it decodes."""

        def __init__(self, name, *api):
            self.capture = real(name, *api)

        def __getattr__(self, name):
            return getattr(self.capture, name)

        def read(self):
            ok, frame = self.capture.read()
            decoded.append(ok)
            return ok, frame

    monkeypatch.setattr(cv2, "VideoCapture", Counting)
    read_video(path)
    assert sum(decoded) == 2 * 12


def test_a_colour_change_with_no_unlit_frame_between_is_two_notes():
    # the left hand hands a key to the right hand: the key never goes dark, but the colour says it was played again
    blue, green = 220.0, 120.0
    frames = [{48: blue, 60: blue}, {60: blue}, {60: green}, {60: green}, {}]
    notes = [n for n in notes_from_frames(frames, fps=10) if n.note == 60]
    assert [(n.t_ms, n.dur_ms) for n in notes] == [(0, 200), (200, 200)]
    assert [n.hand for n in notes] == ["left", "right"]


@pytest.mark.parametrize(("apart", "hands"), [(15.0, {"right"}), (30.0, {"left", "right"})])
def test_hand_colours_within_25_degrees_of_hue_are_one_hand(apart, hands):
    frames = [{48: 100.0, 72: 100.0 + apart}] * 2
    assert {n.hand for n in notes_from_frames(frames, fps=10)} == hands


@pytest.mark.parametrize(("third", "hand"), [(74, "right"), (50, "left")])
def test_one_colour_only_is_one_hand_named_by_the_middle_note(third, hand):
    # with one colour the notes on both sides of middle C are one hand, named by where most of them sit
    frames = [{48: 120.0, 72: 120.0}, {}, {third: 120.0}]
    assert {n.hand for n in notes_from_frames(frames, fps=10)} == {hand}


def test_more_notes_than_an_uploaded_midi_file_may_hold_are_refused(monkeypatch):
    # a flicker video makes a note on every key every two frames, so its notes are capped as a MIDI file's are
    assert MAX_NOTES == 50_000
    flicker = [{n: 120.0 for n in range(60, 70)} if i % 2 == 0 else {} for i in range(20)]
    monkeypatch.setattr(video, "MAX_NOTES", 100)
    assert len(notes_from_frames(flicker, fps=10)) == 100
    with pytest.raises(ValueError, match="more than 100 notes"):
        notes_from_frames([*flicker, {60: 120.0}], fps=10)


def test_a_video_longer_than_two_hours_is_refused(tmp_path, monkeypatch):
    assert MAX_DURATION_MS == 2 * 60 * 60 * 1000
    path = tmp_path / "short.mp4"
    still_video(path, frames=12)  # the last frame starts at 366.7 ms
    monkeypatch.setattr(video, "MAX_DURATION_MS", 367)
    assert len(read_video(path)[0].keys) == 61
    monkeypatch.setattr(video, "MAX_DURATION_MS", 366)
    with pytest.raises(ValueError, match="longer than"):
        read_video(path)


def test_note_times_follow_the_video_frame_rate(tmp_path):
    layout = LAYOUTS["61 keys, 960x300, strip higher up"]
    notes = [VideoNote(400, 400, 60, "right"), VideoNote(1000, 600, 64, "right")]
    path = tmp_path / "slow.mp4"
    write_video(path, layout, notes, fps=15)
    assert read_video(path)[1] == notes


def test_an_end_is_measured_from_the_written_end_not_the_length():
    # the right length starting 30 ms late ends 30 ms late
    report = accuracy(
        [VideoNote(30, 400, 60, "right")], [VideoNote(0, 400, 60, "right")], end_tolerance_ms=20
    )
    assert (report.matched, report.ends_right, report.end_errors_ms) == (1, 0, [30])


def test_the_harness_matches_as_many_notes_as_it_can():
    # nearest first would pair 30 with 25 and leave 0 with nothing, though 0 and 25, 30 and 75 both fit
    reference = [VideoNote(0, 100, 60, "right"), VideoNote(30, 100, 60, "right")]
    detected = [VideoNote(25, 100, 60, "right"), VideoNote(75, 100, 60, "right")]
    assert accuracy(detected, reference, onset_tolerance_ms=50).matched == 2


def test_a_video_larger_than_max_pixels_is_refused(tmp_path, monkeypatch):
    path = tmp_path / "short.mp4"
    still_video(path)
    assert len(read_video(path, max_pixels=960 * 300)[0].keys) == 61
    decoded = []
    real = cv2.VideoCapture

    class Counting:
        def __init__(self, *args):
            self.capture = real(*args)

        def __getattr__(self, name):
            return getattr(self.capture, name)

        def read(self):
            decoded.append(1)
            return self.capture.read()

    monkeypatch.setattr(cv2, "VideoCapture", Counting)
    with pytest.raises(ValueError, match="960 by 300"):
        read_video(path, max_pixels=960 * 300 - 1)
    # refused on the size the container reports, before a single frame is decoded
    assert decoded == []


def _header_sizes(data: bytes, start: int, end: int, found: list[tuple[str, int]]) -> None:
    """Where the track header and the sample description of an MP4 store the picture size."""
    at = start
    while at + 8 <= end:
        size, kind = struct.unpack(">I4s", data[at : at + 8])
        if size < 8:
            return
        if kind in {b"moov", b"trak", b"mdia", b"minf", b"stbl"}:
            _header_sizes(data, at + 8, at + size, found)
        elif kind == b"tkhd":
            found.append(("tkhd", at + (96 if data[at + 8] == 1 else 84)))
        elif kind == b"stsd":
            found.append(("stsd", at + 16 + 32))
        at += size


def test_a_header_that_claims_a_smaller_picture_is_refused(tmp_path):
    path = tmp_path / "liar.mp4"
    still_video(path)
    data = bytearray(path.read_bytes())
    found: list[tuple[str, int]] = []
    _header_sizes(data, 0, len(data), found)
    assert {kind for kind, _ in found} == {"tkhd", "stsd"}
    for kind, at in found:
        if kind == "tkhd":
            data[at : at + 8] = struct.pack(">II", 320 << 16, 100 << 16)
        else:
            data[at : at + 4] = struct.pack(">HH", 320, 100)
    path.write_bytes(bytes(data))
    with pytest.raises(ValueError, match="960 by 300"):
        read_video(path, max_pixels=320 * 100)


def test_a_reader_that_reports_a_smaller_picture_is_caught_at_the_first_frame(tmp_path, monkeypatch):
    # this OpenCV reports the decoded size, but a build or backend that reports the header's would pass the first
    # check, so the first decoded frame is measured too
    path = tmp_path / "short.mp4"
    still_video(path)
    real = cv2.VideoCapture

    class Claiming:
        def __init__(self, *args):
            self.capture = real(*args)

        def __getattr__(self, name):
            return getattr(self.capture, name)

        def get(self, prop):
            small = {cv2.CAP_PROP_FRAME_WIDTH: 320.0, cv2.CAP_PROP_FRAME_HEIGHT: 100.0}
            return small.get(prop, self.capture.get(prop))

    monkeypatch.setattr(cv2, "VideoCapture", Claiming)
    with pytest.raises(ValueError, match="960 by 300"):
        read_video(path, max_pixels=320 * 100)


@pytest.mark.parametrize("name", ["upload.mp4", "upload.m3u8"])
def test_a_playlist_or_concat_script_cannot_open_other_files(tmp_path, name):
    # FFmpeg picks the format from the content, so a few lines of text could read another upload or any file
    (tmp_path / "elsewhere").mkdir()
    secret = tmp_path / "elsewhere" / "secret.mp4"
    still_video(secret)
    still_video(tmp_path / "sibling.mp4")
    if name.endswith(".mp4"):
        text = "ffconcat version 1.0\nfile 'sibling.mp4'\n"
    else:
        text = f"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.5,\n{secret}\n#EXT-X-ENDLIST\n"
    crafted = tmp_path / name
    crafted.write_text(text)
    assert len(read_video(tmp_path / "sibling.mp4")[0].keys) == 61
    with pytest.raises(ValueError, match="could not be opened|no frames"):
        read_video(crafted)
