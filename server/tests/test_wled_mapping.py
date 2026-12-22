"""How a note becomes a WLED colour and brightness: the six hue sectors and the brightness floor."""

import pytest

from app.integrations.wled import _hue_to_rgb, note_to_hue, state_for_note

pytestmark = pytest.mark.no_clean  # nothing here touches the database


@pytest.mark.parametrize(
    ("hue", "rgb"),
    [
        (0, (255, 0, 0)),  # red
        (65535 // 6, (255, 255, 0)),  # the end of sector 0 rounds to yellow
        (round(65535 * 1 / 6) + 1, (255, 255, 0)),  # sector 1 starts at yellow
        (round(65535 * 2 / 6), (0, 255, 0)),  # green
        (round(65535 * 3 / 6), (0, 255, 255)),  # cyan
        (round(65535 * 4 / 6), (0, 0, 255)),  # blue
        (round(65535 * 5 / 6), (255, 0, 255)),  # magenta
        (65535, (255, 0, 0)),  # the full turn wraps to red
    ],
)
def test_the_sector_edges(hue, rgb):
    assert _hue_to_rgb(hue) == rgb


@pytest.mark.parametrize("sector", range(6))
def test_each_sector_holds_one_channel_full_and_one_off(sector):
    middle = round(65535 * (sector + 0.5) / 6)
    r, g, b = _hue_to_rgb(middle)
    channels = sorted((r, g, b))
    assert channels[0] == 0 and channels[2] == 255
    assert 120 <= channels[1] <= 135  # halfway through a sector the third channel is half on
    sectors = [(255, None, 0), (None, 255, 0), (0, 255, None), (0, None, 255), (None, 0, 255), (255, 0, None)]
    full = sectors[sector]
    for want, got in zip(full, (r, g, b), strict=True):
        assert want is None or want == got, (sector, (r, g, b))


def test_the_twelve_pitch_classes_get_twelve_colours_and_octaves_share_one():
    colours = {_hue_to_rgb(note_to_hue(n)) for n in range(60, 72)}
    assert len(colours) == 12
    assert all(note_to_hue(n) == note_to_hue(n + 12) for n in range(0, 116))


@pytest.mark.parametrize(
    ("velocity", "brightness"), [(0, 8), (1, 8), (3, 8), (4, 8), (5, 10), (64, 128), (127, 254), (200, 255)]
)
def test_brightness_has_a_floor_of_8_and_a_ceiling_of_255(velocity, brightness):
    state = state_for_note(60, velocity)
    assert state["bri"] == brightness
    assert state["on"] is True
    assert state["seg"] == [{"col": [list(_hue_to_rgb(note_to_hue(60)))]}]
