"""The Spotify link end to end against a local fake of Spotify's two hosts."""

import secrets
import socket
import threading
import time
import uuid
from urllib.parse import parse_qs, urlsplit

import psycopg
import pytest
from fastapi.testclient import TestClient

from app.config import Settings
from app.integrations import spotify
from app.integrations.fetch import FetchError, parse_reply, request
from app.main import create_app
from app.outbound import _connect
from app.routers import integrations

from .fake_spotify import CLIENT_ID, CLIENT_SECRET, FakeSpotify, track
from .helpers import sign_up

REDIRECT = "http://127.0.0.1:5173/"
CALLBACK = "/api/v1/integrations/spotify/callback"
FINISH = "/api/v1/integrations/spotify/finish"
LEARN = "/api/v1/integrations/spotify/learn-list"
STATUS = "/api/v1/integrations/spotify"


@pytest.fixture()
def fake():
    server = FakeSpotify()
    yield server
    server.close()


@pytest.fixture()
def spotify_settings(settings: Settings) -> Settings:
    return Settings(
        **{
            **settings.__dict__,
            "spotify_client_id": CLIENT_ID,
            "spotify_client_secret": CLIENT_SECRET,
            "spotify_redirect_uri": REDIRECT,
        }
    )


@pytest.fixture()
def sp(spotify_settings, fake):
    with TestClient(create_app(spotify_settings)) as test_client:
        test_client.app.state.spotify_api = spotify.SpotifyApi(fake.url, fake.url, allow_private=True)
        yield test_client


def start(client, person) -> str:
    response = client.get("/api/v1/integrations/spotify/authorise", headers=person.headers)
    assert response.status_code == 200, response.text
    return parse_qs(urlsplit(response.json()["url"]).query)["state"][0]


def finish(client, person, state, code="good-1"):
    return client.post(FINISH, json={"state": state, "code": code}, headers=person.headers)


def link(client, person, code="good-1"):
    state = start(client, person)
    return finish(client, person, state, code), state


def expire(database_url):
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("UPDATE integration_accounts SET expires_at = now() - interval '1 minute'")


def rows(database_url, sql, *args):
    with psycopg.connect(database_url) as conn:
        return conn.execute(sql, args).fetchall()


def add_song(database_url, owner_id, title, artist=None) -> str:
    with psycopg.connect(database_url, autocommit=True) as conn:
        row = conn.execute(
            "INSERT INTO songs (owner_id, title, artist, source_kind, import_state) VALUES (%s,%s,%s,'midi','ready')"
            " RETURNING id",
            (owner_id, title, artist),
        ).fetchone()
    return str(row[0])


def test_the_authorise_address_asks_for_the_two_listening_scopes_with_a_state(sp):
    person = sign_up(sp)
    url = sp.get("/api/v1/integrations/spotify/authorise", headers=person.headers).json()["url"]
    query = parse_qs(urlsplit(url).query)
    assert url.startswith("https://accounts.spotify.com/authorize?")
    assert set(query["scope"][0].split()) == {"user-top-read", "user-read-recently-played"}
    assert query["client_id"] == [CLIENT_ID] and query["redirect_uri"] == [REDIRECT]
    assert len(query["state"][0]) >= 40
    # without it Spotify skips its page for someone who approved before, so one opened address would link
    assert query["show_dialog"] == ["true"]


def test_linking_stores_the_tokens_sealed_and_spends_the_state(sp, fake, database_url):
    person = sign_up(sp)
    response, _state = link(sp, person)
    assert response.status_code == 200, response.text
    assert response.json() == {"linked": True, "scope": ["user-read-recently-played", "user-top-read"]}
    token_call = next(r for r in fake.requests if r["path"] == "/api/token")
    assert token_call["form"] == {
        "grant_type": "authorization_code",
        "code": "good-1",
        "redirect_uri": REDIRECT,
    }
    (stored,) = rows(database_url, "SELECT access_enc, refresh_enc, scope FROM integration_accounts")
    access, refresh = next(iter(fake.access_tokens)), next(iter(fake.refresh_tokens))
    assert access.encode() not in bytes(stored[0]) and refresh.encode() not in bytes(stored[1])
    assert stored[2] == "user-read-recently-played user-top-read"
    assert rows(database_url, "SELECT * FROM integration_states") == []
    status = sp.get("/api/v1/integrations/spotify", headers=person.headers).json()
    assert status["linked"] is True and status["configured"] is True


def test_a_state_works_once(sp, fake):
    person = sign_up(sp)
    first, state = link(sp, person)
    assert first.status_code == 200
    calls = len(fake.requests)
    again = finish(sp, person, state, "good-2")
    assert again.status_code == 400
    assert len(fake.requests) == calls  # refused before Spotify was asked anything


def test_a_made_up_or_expired_state_is_refused(sp, fake, database_url):
    person = sign_up(sp)
    assert finish(sp, person, "x" * 43).status_code == 400
    state = start(sp, person)
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("UPDATE integration_states SET expires_at = now() - interval '1 second'")
    assert finish(sp, person, state).status_code == 400
    assert fake.requests == []
    assert rows(database_url, "SELECT * FROM integration_accounts") == []


def test_a_wider_scope_than_asked_is_refused_and_nothing_is_stored(sp, fake, database_url):
    person = sign_up(sp)
    fake.scope = "user-top-read user-read-recently-played user-read-private"
    response, _ = link(sp, person)
    assert response.status_code == 400
    assert "two listening scopes" in response.text
    assert rows(database_url, "SELECT * FROM integration_accounts") == []


def test_spotify_refusing_the_code_stores_nothing(sp, fake, database_url):
    person = sign_up(sp)
    response, _ = link(sp, person, code="bad-code")
    assert response.status_code == 502
    assert rows(database_url, "SELECT * FROM integration_accounts") == []


def test_the_old_callback_links_nothing_and_says_to_finish_in_the_studio(sp, fake, database_url):
    person = sign_up(sp)
    state = start(sp, person)
    page = sp.get(CALLBACK, params={"state": state, "code": "good-1"})
    assert page.status_code == 410 and "Studio" in page.text
    assert page.headers["x-frame-options"] == "DENY"
    assert page.headers["x-content-type-options"] == "nosniff"
    assert page.headers["referrer-policy"] == "no-referrer"
    assert "frame-ancestors 'none'" in page.headers["content-security-policy"]
    assert fake.requests == [] and rows(database_url, "SELECT * FROM integration_accounts") == []
    # the state was not touched, so the Studio can still finish the link
    assert finish(sp, person, state).status_code == 200


def test_the_learn_list_matches_library_songs_by_normalised_title_and_artist(sp, fake, database_url):
    person, other = sign_up(sp), sign_up(sp)
    clair = add_song(database_url, person.id, "Clair de Lune", "Claude Debussy")
    gymno = add_song(database_url, person.id, "Gymnopedie no 1")  # no artist, no accent
    add_song(database_url, person.id, "Clair de Lune", "Someone Else")
    add_song(database_url, other.id, "River Flows in You", "Yiruma")  # the other account's song never matches
    assert link(sp, person)[0].status_code == 200
    response = sp.get("/api/v1/integrations/spotify/learn-list", headers=person.headers)
    assert response.status_code == 200, response.text
    items = response.json()["items"]
    by_title = {i["title"]: i for i in items}
    assert by_title["Clair de Lune"]["song_id"] == clair
    assert by_title["Clair de Lune"]["top_rank"] == 1 and by_title["Clair de Lune"]["recent_plays"] == 1
    assert by_title["Gymnopédie No. 1"]["song_id"] == gymno
    assert by_title["River Flows in You"]["song_id"] is None
    assert len(items) == 3  # the remastered recent play is the same piece as the top track
    assert [i["song_id"] is None for i in items] == [False, False, True]


def test_an_expired_token_is_refreshed_before_use(sp, fake, database_url):
    person = sign_up(sp)
    link(sp, person)
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("UPDATE integration_accounts SET expires_at = now() - interval '1 minute'")
    before = rows(database_url, "SELECT access_enc FROM integration_accounts")[0][0]
    assert sp.get("/api/v1/integrations/spotify/learn-list", headers=person.headers).status_code == 200
    grants = [r["form"]["grant_type"] for r in fake.requests if r["path"] == "/api/token"]
    assert grants == ["authorization_code", "refresh_token"]
    assert rows(database_url, "SELECT access_enc FROM integration_accounts")[0][0] != before


def test_a_token_spotify_ended_early_is_refreshed_once(sp, fake):
    person = sign_up(sp)
    fake.return_refresh = False  # the refresh answer may leave the refresh token out
    link(sp, person)
    fake.access_tokens.clear()
    assert sp.get("/api/v1/integrations/spotify/learn-list", headers=person.headers).status_code == 200
    fake.revoke_all_access = True
    # a fresh token that is refused as well means the grant is gone, so the link goes and the status says so
    assert sp.get(LEARN, headers=person.headers).status_code == 409
    assert sp.get(STATUS, headers=person.headers).json()["linked"] is False


def test_chunked_replies_are_read(sp, fake):
    fake.chunked = True
    fake.top = [track(f"Piece {i}", "Composer") for i in range(50)]
    person = sign_up(sp)
    assert link(sp, person)[0].status_code == 200
    items = sp.get("/api/v1/integrations/spotify/learn-list", headers=person.headers).json()["items"]
    assert len(items) == 52


def test_unlinking_deletes_the_tokens_and_only_the_callers(sp, fake, database_url):
    a, b = sign_up(sp), sign_up(sp)
    link(sp, a)
    link(sp, b, code="good-b")
    assert sp.delete("/api/v1/integrations/spotify", headers=b.headers).status_code == 204
    assert rows(database_url, "SELECT user_id::text FROM integration_accounts") == [(a.id,)]
    assert sp.get("/api/v1/integrations/spotify/learn-list", headers=b.headers).status_code == 409
    assert sp.get("/api/v1/integrations/spotify/learn-list", headers=a.headers).status_code == 200
    assert sp.get("/api/v1/integrations/spotify", headers=b.headers).json()["linked"] is False


def test_a_state_is_finished_only_by_the_account_that_asked_for_it(sp, fake, database_url):
    # the attacker A asks for an authorise address and gets B to open it: B's browser comes back with B's code and
    # A's state. B's Studio sends them with B's sign-in. The server refuses because the state is not B's
    a, b = sign_up(sp), sign_up(sp)
    state = start(sp, a)
    refused = finish(sp, b, state)
    assert refused.status_code == 400
    assert fake.requests == [] and rows(database_url, "SELECT * FROM integration_accounts") == []
    assert len(rows(database_url, "SELECT * FROM integration_states")) == 1
    assert sp.get(STATUS, headers=a.headers).json()["linked"] is False
    assert finish(sp, a, state).status_code == 200
    assert rows(database_url, "SELECT user_id::text FROM integration_accounts") == [(a.id,)]
    assert sp.get(LEARN, headers=b.headers).status_code == 409


def test_the_route_reads_the_apps_settings_not_the_environment(client, monkeypatch):
    # a full set in the environment, so a route that read it instead of the app's settings would answer 200
    monkeypatch.setenv("SPOTIFY_CLIENT_ID", "from-the-environment")
    monkeypatch.setenv("SPOTIFY_CLIENT_SECRET", "environment")
    monkeypatch.setenv("SPOTIFY_REDIRECT_URI", REDIRECT)
    person = sign_up(client)
    assert client.get("/api/v1/integrations/spotify/authorise", headers=person.headers).status_code == 503


def test_the_real_hosts_are_reached_only_at_public_addresses(fake):
    api = spotify.SpotifyApi(fake.url, fake.url)  # the default: no private addresses
    with pytest.raises(spotify.SpotifyError, match="blocked"):
        api.exchange("good-1", REDIRECT, CLIENT_ID, CLIENT_SECRET)
    assert fake.requests == []


@pytest.mark.parametrize("secret", ["", "short", "change-me-change-me-change-me", "0123456789abcde"])
def test_the_server_refuses_to_start_with_a_weak_client_secret(settings, secret):
    bad = Settings(
        **{
            **settings.__dict__,
            "spotify_client_id": CLIENT_ID,
            "spotify_client_secret": secret,
            "spotify_redirect_uri": REDIRECT,
        }
    )
    with pytest.raises(RuntimeError, match="SPOTIFY_CLIENT_SECRET"):
        create_app(bad)


def test_a_sealed_token_opens_only_for_its_own_account_and_kind():
    box = spotify.TokenBox("k" * 10 + "0123456789abcdefghijklmnop")
    a, b = uuid.uuid4(), uuid.uuid4()
    sealed = box.seal(a, "access", "acc-123")
    assert box.open(a, "access", sealed) == "acc-123"
    for user, kind in ((b, "access"), (a, "refresh")):
        with pytest.raises(spotify.SpotifyError):
            box.open(user, kind, sealed)


@pytest.mark.parametrize(
    ("raw", "clean"),
    [
        ("Clair de Lune - Remastered 2011", "clair de lune"),
        ("Gymnopédie No. 1", "gymnopedie no 1"),
        ("Song (feat. Someone)", "song"),
        ("Track ft. Other", "track"),
        ("Rock & Roll [Live]", "rock and roll"),
        ("Yesterday - Live At The BBC", "yesterday"),
    ],
)
def test_titles_are_normalised(raw, clean):
    assert spotify.normalise(raw) == clean


def test_scope_check():
    both = "user-read-recently-played user-top-read"
    assert spotify.check_scope("user-top-read user-read-recently-played") == both
    for bad, why in (
        (None, "did not say"),
        (5, "not text"),
        ("user-top-read", "did not grant user-read-recently-played"),
        ("", "did not grant"),
        ("user-top-read user-read-recently-played streaming", "more than"),
    ):
        with pytest.raises(spotify.ScopeRefused, match=why):
            spotify.check_scope(bad)


def test_reply_parsing_refuses_oversized_and_broken_replies():
    assert parse_reply(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok").body == b"ok"
    # each refusal names its reason, so a missing size check cannot pass on a later check failing instead
    with pytest.raises(FetchError, match="larger"):
        parse_reply(b"HTTP/1.1 200 OK\r\nContent-Length: 999999999\r\n\r\n", max_bytes=1024)
    with pytest.raises(FetchError, match="larger"):
        parse_reply(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nfffff\r\nxx", max_bytes=1024)
    with pytest.raises(FetchError, match="not HTTP"):
        parse_reply(b"SSH-2.0-OpenSSH\r\n\r\n")


# ---- the second review round


def test_a_signed_in_finish_is_the_only_way_to_link(sp, fake):
    person = sign_up(sp)
    state = start(sp, person)
    assert sp.post(FINISH, json={"state": state, "code": "good-1"}).status_code == 401
    assert fake.requests == []


def test_the_state_and_the_code_are_held_to_their_lengths(sp, fake):
    person = sign_up(sp)
    state = start(sp, person)
    # 422 before any lookup or Spotify call, so a huge value costs nothing
    assert finish(sp, person, "s" * (spotify.MAX_STATE + 1)).status_code == 422
    assert finish(sp, person, "s" * spotify.MAX_STATE).status_code == 400
    assert finish(sp, person, state, "good-" + "x" * (spotify.MAX_CODE - 4)).status_code == 422
    assert fake.requests == []
    assert finish(sp, person, state, "good-" + "x" * (spotify.MAX_CODE - 5)).status_code == 200


def test_unlinking_spends_the_states_still_waiting(sp, fake, database_url):
    person = sign_up(sp)
    state = start(sp, person)
    assert sp.delete(STATUS, headers=person.headers).status_code == 204
    assert finish(sp, person, state).status_code == 400
    assert fake.requests == [] and rows(database_url, "SELECT * FROM integration_accounts") == []


@pytest.mark.parametrize(
    "extra",
    [
        {"token_type": "mac"},
        {"token_type": 5},
        {"token_type": None},
        {"access_token": "acc\u00e9"},
        {"access_token": "acc\ud800"},
        {"access_token": "a" * (spotify.MAX_TOKEN + 1)},
        {"expires_in": 0},
        {"expires_in": -5},
        {"expires_in": 86401},
        {"expires_in": True},
        {"expires_in": "3600"},
    ],
)
def test_a_malformed_token_answer_stores_nothing(sp, fake, database_url, extra):
    fake.token_extra = extra
    person = sign_up(sp)
    assert link(sp, person)[0].status_code == 502
    assert rows(database_url, "SELECT * FROM integration_accounts") == []


def test_a_day_long_token_is_accepted(sp, fake):
    fake.expires_in = 86400
    assert link(sp, sign_up(sp))[0].status_code == 200


@pytest.mark.parametrize(
    "raw",
    [
        b"[" * 100_000,
        b'{"access_token": "a\\ud800", "token_type": "Bearer", "expires_in": 3600, "refresh_token": "r",'
        b' "scope": "user-top-read user-read-recently-played"}',
    ],
)
def test_a_broken_token_answer_is_a_502_not_a_500(sp, fake, raw):
    fake.token_body = raw
    assert link(sp, sign_up(sp))[0].status_code == 502


def test_odd_track_fields_are_skipped_or_made_safe(sp, fake):
    fake.top = [
        {"name": "Numbers", "artists": 5},
        {"name": "Truth", "artists": True},
        {"name": "Lone \ud800 half", "artists": [{"name": "Half \udfff"}]},
        track("Long", "n" * 1000, *[f"Extra {i}" for i in range(20)]),
    ]
    fake.recent = []
    person = sign_up(sp)
    link(sp, person)
    response = sp.get(LEARN, headers=person.headers)
    assert response.status_code == 200, response.text
    by_title = {i["title"]: i for i in response.json()["items"]}
    assert by_title["Numbers"]["artists"] == [] and by_title["Truth"]["artists"] == []
    assert by_title["Lone ? half"]["artists"] == ["Half ?"]
    long = by_title["Long"]["artists"]
    assert len(long) == spotify.MAX_ARTISTS and long[0] == "n" * spotify.MAX_NAME


def test_a_library_song_matches_only_with_no_artist_or_a_shared_one():
    library = {"song": [{"id": "x", "artist": "Other Person"}]}
    assert spotify._match("song", ("Someone",), library) is None
    assert spotify._match("song", ("Other Person",), library) == "x"
    assert spotify._match("song", ("Someone",), {"song": [{"id": "y", "artist": None}]}) == "y"


@pytest.mark.parametrize(
    ("raw", "clean"),
    [
        ("Song - Part 1 - 2011 Remaster", "song part 1"),
        ("Andante - Allegro", "andante allegro"),
        ("Live - Remastered", "live"),
        (" - Live", "live"),
        ("Feat of Clay", "feat of clay"),
        ("Ft. Lauderdale", "ft lauderdale"),
        ("(Intro) Feat of Clay", "feat of clay"),
        ("Song - feat. Someone", "song"),
        ("Song (feat. Someone)", "song"),
    ],
)
def test_only_a_version_after_the_last_dash_is_set_aside(raw, clean):
    assert spotify.normalise(raw) == clean


def test_normalising_a_long_hostile_title_is_quick():
    began = time.monotonic()
    spotify.normalise("a - " * 20_000 + "x")
    spotify.normalise("x -  " + "-" * 50_000)
    assert time.monotonic() - began < 2.0


def test_authorise_is_limited_each_hour(sp, monkeypatch):
    monkeypatch.setattr(integrations, "AUTHORISE_PER_HOUR", 2)
    person = sign_up(sp)
    start(sp, person)
    start(sp, person)
    assert sp.get("/api/v1/integrations/spotify/authorise", headers=person.headers).status_code == 429


def test_finish_is_limited_each_hour(sp, fake, monkeypatch):
    monkeypatch.setattr(integrations, "AUTHORISE_PER_HOUR", 2)
    person = sign_up(sp)
    for _ in range(2):
        assert finish(sp, person, "x" * 43).status_code == 400
    assert finish(sp, person, "x" * 43).status_code == 429


def test_learn_lists_are_limited_each_hour(sp, fake, monkeypatch):
    monkeypatch.setattr(integrations, "LEARN_LISTS_PER_HOUR", 2)
    person = sign_up(sp)
    link(sp, person)
    assert [sp.get(LEARN, headers=person.headers).status_code for _ in range(3)] == [200, 200, 429]


@pytest.mark.parametrize("status", [403, 429, 500])
def test_spotify_refusing_the_api_is_a_502_and_keeps_the_link(sp, fake, status):
    person = sign_up(sp)
    link(sp, person)
    fake.api_status = status
    assert sp.get(LEARN, headers=person.headers).status_code == 502
    assert sp.get(STATUS, headers=person.headers).json()["linked"] is True


def test_two_learn_lists_at_once_spend_one_refresh_token(sp, fake, database_url):
    person = sign_up(sp)
    link(sp, person)
    expire(database_url)
    api = sp.app.state.spotify_api
    real = spotify.SpotifyApi.refresh

    def slow(refresh_token, client_id, client_secret):
        time.sleep(0.5)  # long enough for the second request to arrive while the first refreshes
        return real(api, refresh_token, client_id, client_secret)

    api.refresh = slow
    results: list[int] = []
    threads = [
        threading.Thread(target=lambda: results.append(sp.get(LEARN, headers=person.headers).status_code))
        for _ in range(2)
    ]
    for t in threads:
        t.start()
    for t in threads:
        t.join(60)
    assert results == [200, 200]
    grants = [r["form"]["grant_type"] for r in fake.requests if r["path"] == "/api/token"]
    assert grants == ["authorization_code", "refresh_token"]


def test_a_refresh_with_other_scopes_drops_the_link(sp, fake, database_url):
    person = sign_up(sp)
    link(sp, person)
    expire(database_url)
    fake.scope = "user-top-read user-read-recently-played user-read-private"
    assert sp.get(LEARN, headers=person.headers).status_code == 409
    assert sp.get(STATUS, headers=person.headers).json()["linked"] is False


def test_a_refresh_token_spotify_no_longer_takes_drops_the_link(sp, fake, database_url):
    person = sign_up(sp)
    link(sp, person)
    expire(database_url)
    fake.refresh_tokens.clear()
    assert sp.get(LEARN, headers=person.headers).status_code == 409
    assert sp.get(STATUS, headers=person.headers).json()["linked"] is False


def test_a_changed_secret_key_shows_the_link_as_gone_without_deleting_it(sp, fake, spotify_settings):
    person = sign_up(sp)
    link(sp, person)
    moved = Settings(**{**spotify_settings.__dict__, "secret_key": secrets.token_urlsafe(48)})
    with TestClient(create_app(moved)) as other:
        other.app.state.spotify_api = spotify.SpotifyApi(fake.url, fake.url, allow_private=True)
        calls = len(fake.requests)
        # the status alone finds the link unreadable, before any learn list is asked for
        assert other.get(STATUS, headers=person.headers).json()["linked"] is False
        assert other.get(LEARN, headers=person.headers).status_code == 409
        assert len(fake.requests) == calls
    # the key was only wrong for a while: with the old one back the link works again, since nothing was deleted
    assert sp.get(STATUS, headers=person.headers).json()["linked"] is True
    assert sp.get(LEARN, headers=person.headers).status_code == 200
    with TestClient(create_app(moved)) as other:
        other.app.state.spotify_api = spotify.SpotifyApi(fake.url, fake.url, allow_private=True)
        # a new link under the new key replaces the row
        assert link(other, person)[0].status_code == 200
        assert other.get(LEARN, headers=person.headers).status_code == 200


def test_a_real_looking_provider_secret_with_little_variety_is_accepted(settings):
    plain = Settings(
        **{
            **settings.__dict__,
            "spotify_client_id": CLIENT_ID,
            "spotify_client_secret": "0f" * 15 + "0a",  # 32 hex characters with little variety
            "spotify_redirect_uri": REDIRECT,
        }
    )
    create_app(plain)


@pytest.mark.parametrize(
    ("uri", "ok"),
    [
        ("http://127.0.0.1:5173/", True),
        ("http://[::1]:5173/", True),
        ("https://studio.example/", True),
        ("http://localhost:5173/", False),
        ("http://192.168.1.20:5173/", False),
        ("http://127.0.0.1/", False),
        ("https://studio.example/#/settings", False),
        ("ftp://studio.example/", False),
    ],
)
def test_the_redirect_address_follows_spotifys_rule(settings, uri, ok):
    app_settings = Settings(
        **{
            **settings.__dict__,
            "spotify_client_id": CLIENT_ID,
            "spotify_client_secret": CLIENT_SECRET,
            "spotify_redirect_uri": uri,
        }
    )
    if ok:
        create_app(app_settings)
    else:
        with pytest.raises(RuntimeError, match="SPOTIFY_REDIRECT_URI"):
            create_app(app_settings)


# ---- the outbound request


def test_each_checked_address_is_tried_until_one_connects(fake):
    port = urlsplit(fake.url).port
    tried: list[str] = []

    def connector(address, port, timeout):
        tried.append(address)
        if address != "127.0.0.1":
            raise ConnectionRefusedError("no route")
        return _connect(address, port, timeout)

    reply = request(
        "GET",
        f"http://spotify.test:{port}/v1/me/top/tracks",
        allow_private=True,
        resolver=lambda host, port: ["::1", "127.0.0.2", "127.0.0.1"],
        connector=connector,
    )
    assert reply.status == 401  # the fake answered, so the third address was reached
    assert tried == ["127.0.0.2", "127.0.0.1"]  # IPv4 first and the dead one passed over


def test_no_address_connecting_is_a_fetch_error():
    def connector(address, port, timeout):
        raise ConnectionRefusedError("no route")

    with pytest.raises(FetchError, match="connection failed"):
        request(
            "GET",
            "http://spotify.test:9/x",
            allow_private=True,
            resolver=lambda host, port: ["127.0.0.2", "::1"],
            connector=connector,
        )


def test_a_header_with_a_line_break_refuses_the_call():
    called: list[str] = []

    def connector(address, port, timeout):
        called.append(address)
        raise AssertionError("nothing should be sent")

    for bad in ("Bearer a\r\nX-Evil: 1", "Bearer a\nb", "a\x00b"):
        with pytest.raises(FetchError, match="line break"):
            request(
                "GET",
                "http://spotify.test:9/x",
                headers={"Authorization": bad},
                allow_private=True,
                resolver=lambda host, port: ["127.0.0.1"],
                connector=connector,
            )
    assert called == []


def test_an_endless_reply_stops_at_the_cap():
    listener = socket.create_server(("127.0.0.1", 0))
    stop = threading.Event()

    def serve():
        conn, _ = listener.accept()
        with conn:
            conn.recv(65536)
            conn.sendall(b"HTTP/1.1 200 OK\r\n\r\n")
            while not stop.is_set():
                try:
                    conn.sendall(b"x" * 65536)
                except OSError:
                    return

    threading.Thread(target=serve, daemon=True).start()
    began = time.monotonic()
    try:
        with pytest.raises(FetchError, match="larger"):
            request(
                "GET", f"http://127.0.0.1:{listener.getsockname()[1]}/", allow_private=True, max_bytes=4096
            )
    finally:
        stop.set()
        listener.close()
    # without the cap the read would go on until the call's deadline and fail as timed out instead
    assert time.monotonic() - began < 5


@pytest.mark.parametrize("length", [b"-1", b"+5", b"1_0", b"0x5", b"5 5"])
def test_a_reply_length_must_be_plain_digits(length):
    with pytest.raises(FetchError, match="not a number"):
        parse_reply(b"HTTP/1.1 200 OK\r\nContent-Length: " + length + b"\r\n\r\nhello")


@pytest.mark.parametrize("size", [b"-1", b"+5", b"1_0", b"0x5", b""])
def test_a_chunk_size_must_be_plain_hex(size):
    with pytest.raises(FetchError, match="not a number"):
        parse_reply(
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + size + b"\r\nhello\r\n0\r\n\r\n"
        )


def test_many_small_chunks_are_read_quickly():
    body = b"1\r\nx\r\n" * 200_000 + b"0\r\n\r\n"
    began = time.monotonic()
    reply = parse_reply(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + body)
    assert reply.body == b"x" * 200_000
    assert time.monotonic() - began < 2.0
