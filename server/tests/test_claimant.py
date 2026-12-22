"""What a hub is shown of the account that claimed it.

The hub reads claimed_by with no JSON escapes and keeps at most 79 bytes of it (firmware/lib/pairing), so the server
sends at most 79 printable ASCII characters and shows any other character as "?". Every character is then one byte,
so the cut never splits one and the hub shows exactly what the server sent.
"""

import pytest

from .helpers import new_hub, sign_up

LONGEST = "a@" + "b" * 248 + ".com"  # 254 characters, the longest address the sign-up takes
CASES = {
    "a quote": ('"x"@example.com', "?***@example.com"),
    "the longest domain": (LONGEST, ("a***@" + LONGEST[2:])[:79]),
    "a letter outside ASCII": ("a@m\u00fcller.de", "a***@m?ller.de"),
    "a backslash": ("a@ex\\ample.com", "a***@ex?ample.com"),
    "a control character": ("a@exa\x01mple.com", "a***@exa?mple.com"),
    "a DEL": ("a@exa\x7fmple.com", "a***@exa?mple.com"),
}


@pytest.mark.parametrize("what", list(CASES))
def test_a_hub_is_shown_its_claimant_in_characters_it_can_read(client, what):
    address, shown = CASES[what]
    owner = sign_up(client, address)
    hub = new_hub(client)
    paired = client.post("/api/v1/devices/pair", json={"code": hub.code}, headers=owner.headers)
    assert paired.status_code == 200
    response = client.get("/api/v1/device", headers=hub.headers)
    assert response.status_code == 200
    assert b"\\" not in response.content  # the hub refuses any JSON escape
    claimed_by = response.json()["claimed_by"]
    assert claimed_by == shown
    assert len(claimed_by) <= 79
    assert all(" " <= c <= "~" for c in claimed_by)


def test_the_longest_address_is_cut_to_79_characters(client):
    owner = sign_up(client, LONGEST)
    hub = new_hub(client)
    client.post("/api/v1/devices/pair", json={"code": hub.code}, headers=owner.headers)
    assert len(client.get("/api/v1/device", headers=hub.headers).json()["claimed_by"]) == 79
