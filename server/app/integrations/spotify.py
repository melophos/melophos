"""Spotify learn list. Listening metadata only, audio never comes from Spotify.

The flow: an account asks for an authorise address and gets one that carries a random state, kept hashed against
that account for ten minutes. Spotify sends the browser back to a Studio page with a code and the state. That page
hands both to the finish route with the account's own sign-in. The state is spent only by the account it was
made for. So a person tricked into opening someone else's authorise address cannot link their listening to that
other account. The code is exchanged with the server's own client secret, a token that grants anything but exactly
the two listening scopes is refused and the tokens are sealed with AES-256-GCM before they are stored.
"""

import base64
import hashlib
import json
import os
import re
import secrets
import unicodedata
from collections.abc import Iterable
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from typing import Any
from urllib.parse import urlencode
from uuid import UUID

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

from ..db import Pool
from ..outbound import Resolver, system_resolver
from .fetch import FetchError, request

AUTHORISE_URL = "https://accounts.spotify.com/authorize"
ACCOUNTS_URL = "https://accounts.spotify.com"
API_URL = "https://api.spotify.com"
SCOPES = ("user-top-read", "user-read-recently-played")
PROVIDER = "spotify"
STATE_SECONDS = 600
# a token counts as expired this long before Spotify says it is, so a request never starts with one about to lapse
EXPIRY_MARGIN = timedelta(seconds=60)
TOP_LIMIT = 50
RECENT_LIMIT = 50
MAX_CODE = 1024
MAX_STATE = 100
MAX_TOKEN = 2048
MAX_NAME = 300
MAX_ARTISTS = 10
# Spotify's tokens are printable ASCII. Anything else could not go in a header and is refused
_TOKEN = re.compile(r"[\x21-\x7e]+")


class SpotifyError(RuntimeError):
    """Spotify did not give a usable answer. The message never holds a token or a code."""


class ScopeRefused(SpotifyError):
    pass


class GrantEnded(SpotifyError):
    """Spotify no longer accepts the stored grant or this server cannot read it. Linking again is the only fix."""


class Unreadable(GrantEnded):
    """The stored tokens do not open with this SECRET_KEY. The row is kept: the key may only be wrong for now, and
    a new link replaces the row."""


class NotLinked(LookupError):
    pass


def authorise_url(client_id: str, redirect_uri: str, state: str = "") -> str:
    query = {
        "client_id": client_id,
        "response_type": "code",
        "redirect_uri": redirect_uri,
        "scope": " ".join(SCOPES),
        # Spotify skips its own page for someone who approved before, so without this one opened address links
        # with no click at all
        "show_dialog": "true",
    }
    if state:
        query["state"] = state
    return f"{AUTHORISE_URL}?{urlencode(query)}"


def new_state() -> str:
    return secrets.token_urlsafe(32)


def state_hash(state: str) -> bytes:
    return hashlib.sha256(b"melophos spotify state\0" + state.encode()).digest()


def check_scope(granted: object) -> str:
    """The granted scopes, normalised. Both listening scopes are needed and anything wider is refused."""
    if granted is None:
        raise ScopeRefused("Spotify did not say which scopes it granted")
    if not isinstance(granted, str):
        raise ScopeRefused("Spotify gave its scopes in a form that is not text")
    scopes = set(granted.split())
    extra = scopes - set(SCOPES)
    if extra:
        raise ScopeRefused("Spotify granted more than the listening scopes: " + " ".join(sorted(extra)))
    missing = set(SCOPES) - scopes
    if missing:
        raise ScopeRefused("Spotify did not grant " + " ".join(sorted(missing)))
    return " ".join(sorted(scopes))


class TokenBox:
    """AES-256-GCM, the same construction as webhook secrets with a key of its own. The account id and the kind of
    token are bound in as associated data, so a sealed token copied to another row or column does not open."""

    def __init__(self, secret_key: str) -> None:
        self._key = hashlib.sha256(b"melophos integration tokens\0" + secret_key.encode()).digest()

    @staticmethod
    def _aad(user_id: UUID, kind: str) -> bytes:
        return user_id.bytes + f"{PROVIDER}:{kind}".encode()

    def seal(self, user_id: UUID, kind: str, token: str) -> bytes:
        nonce = os.urandom(12)
        return nonce + AESGCM(self._key).encrypt(nonce, token.encode(), self._aad(user_id, kind))

    def open(self, user_id: UUID, kind: str, sealed: bytes) -> str:
        try:
            return AESGCM(self._key).decrypt(sealed[:12], sealed[12:], self._aad(user_id, kind)).decode()
        except InvalidTag as error:
            raise Unreadable("a stored Spotify token cannot be read with this SECRET_KEY") from error


@dataclass(frozen=True)
class Tokens:
    access: str
    refresh: str
    expires_at: datetime
    scope: str


@dataclass(frozen=True)
class Track:
    title: str
    artists: tuple[str, ...]


class SpotifyApi:
    """The two fixed Spotify hosts. Tests point it at a local fake, which is the only reason the URLs can change."""

    def __init__(
        self,
        accounts_url: str = ACCOUNTS_URL,
        api_url: str = API_URL,
        *,
        allow_private: bool = False,
        resolver: Resolver = system_resolver,
    ) -> None:
        self.accounts_url = accounts_url.rstrip("/")
        self.api_url = api_url.rstrip("/")
        self._allow_private = allow_private
        self._resolver = resolver

    def _token_call(self, form: dict[str, str], client_id: str, client_secret: str) -> dict[str, Any]:
        basic = base64.b64encode(f"{client_id}:{client_secret}".encode()).decode()
        try:
            reply = request(
                "POST",
                f"{self.accounts_url}/api/token",
                body=urlencode(form).encode(),
                headers={
                    "Authorization": f"Basic {basic}",
                    "Content-Type": "application/x-www-form-urlencoded",
                    "Accept": "application/json",
                },
                allow_private=self._allow_private,
                resolver=self._resolver,
            )
        except FetchError as error:
            raise SpotifyError(f"the Spotify token call failed: {error}") from error
        body = _json(reply.body)
        if reply.status != 200:
            given = body.get("error")
            reason = given if isinstance(given, str) else ""
            if reply.status == 400 and reason == "invalid_grant" and form["grant_type"] == "refresh_token":
                raise GrantEnded("Spotify no longer accepts this link")
            raise SpotifyError(f"Spotify refused the token call ({reply.status} {reason[:40]})".strip())
        return body

    def exchange(self, code: str, redirect_uri: str, client_id: str, client_secret: str) -> Tokens:
        body = self._token_call(
            {"grant_type": "authorization_code", "code": code, "redirect_uri": redirect_uri},
            client_id,
            client_secret,
        )
        return _tokens(body, previous_refresh=None)

    def refresh(self, refresh_token: str, client_id: str, client_secret: str) -> Tokens:
        body = self._token_call(
            {"grant_type": "refresh_token", "refresh_token": refresh_token}, client_id, client_secret
        )
        return _tokens(body, previous_refresh=refresh_token)

    def get(self, path: str, access_token: str) -> tuple[int, dict[str, Any]]:
        try:
            reply = request(
                "GET",
                f"{self.api_url}{path}",
                headers={"Authorization": f"Bearer {access_token}", "Accept": "application/json"},
                allow_private=self._allow_private,
                resolver=self._resolver,
            )
        except FetchError as error:
            raise SpotifyError(f"the Spotify request failed: {error}") from error
        return reply.status, _json(reply.body)

    def listening(self, access_token: str) -> tuple[list[Track], list[Track]] | None:
        """Top and recent tracks. None when Spotify says the token is no longer valid."""
        found: list[list[Track]] = []
        for path, key in (
            (f"/v1/me/top/tracks?limit={TOP_LIMIT}&time_range=medium_term", None),
            (f"/v1/me/player/recently-played?limit={RECENT_LIMIT}", "track"),
        ):
            status, body = self.get(path, access_token)
            if status == 401:
                return None
            if status != 200:
                raise SpotifyError(f"Spotify answered {status}")
            found.append(_tracks(body, key))
        return found[0], found[1]


def _json(raw: bytes) -> dict[str, Any]:
    try:
        parsed = json.loads(raw or b"{}")
    except (ValueError, RecursionError) as error:
        # a reply nested deeply enough runs the parser out of stack, which is a broken reply like any other
        raise SpotifyError("Spotify answered with something that is not JSON") from error
    return parsed if isinstance(parsed, dict) else {}


def _usable_token(value: object) -> bool:
    return isinstance(value, str) and len(value) <= MAX_TOKEN and _TOKEN.fullmatch(value) is not None


def _tokens(body: dict[str, Any], previous_refresh: str | None) -> Tokens:
    access = body.get("access_token")
    # a refresh answer may leave the refresh token out, which means the old one still works
    refresh = body.get("refresh_token") or previous_refresh
    expires_in = body.get("expires_in")
    token_type = body.get("token_type")
    if not isinstance(token_type, str) or token_type.lower() != "bearer" or not _usable_token(access):
        raise SpotifyError("Spotify did not return a bearer token")
    if not _usable_token(refresh):
        raise SpotifyError("Spotify did not return a refresh token")
    # a bool is an int to Python but true is not a lifetime
    if isinstance(expires_in, bool) or not isinstance(expires_in, int) or not 0 < expires_in <= 86400:
        raise SpotifyError("Spotify returned a token with no sensible lifetime")
    assert isinstance(access, str) and isinstance(refresh, str)
    scope = check_scope(body.get("scope"))
    return Tokens(access, refresh, datetime.now(UTC) + timedelta(seconds=expires_in), scope)


def _text(value: str) -> str:
    # cut first, then swap a lone surrogate for "?" so the answer can always be written as UTF-8
    return value[:MAX_NAME].encode("utf-8", "replace").decode("utf-8")


def _tracks(body: dict[str, Any], key: str | None) -> list[Track]:
    items = body.get("items")
    tracks: list[Track] = []
    if not isinstance(items, list):
        return tracks
    for item in items:
        track = item.get(key) if key and isinstance(item, dict) else item
        if not isinstance(track, dict) or not isinstance(track.get("name"), str):
            continue
        listed = track.get("artists")
        artists = tuple(
            _text(a["name"])
            for a in (listed if isinstance(listed, list) else [])[:MAX_ARTISTS]
            if isinstance(a, dict) and isinstance(a.get("name"), str)
        )
        tracks.append(Track(_text(track["name"]), artists))
    return tracks


# the words after a release title's last " - " that say which version it is, not what the piece is
_VERSION_WORDS = frozenset(
    (
        "remaster",
        "remastered",
        "live",
        "version",
        "edit",
        "mix",
        "mono",
        "stereo",
        "acoustic",
        "demo",
        "recorded",
    )
    + ("from",)
)
_BRACKETS = re.compile(r"[\(\[][^\)\]]*[\)\]]")
# a featured artist follows the title after a space or " - ", never starts it: "Feat of Clay" and "Ft. Lauderdale"
# are titles. Bracketed ones such as "(feat. X)" have gone with the brackets already
_FEATURING = re.compile(r"\s(?:-\s+)?(?:feat|ft|featuring)\b", re.IGNORECASE)


def normalise(text: str) -> str:
    """Lower case, no accents, no bracketed or version suffix, no featured artists, words separated by one space."""
    head, dash, tail = text.rpartition(" - ")
    if dash and head.strip() and _VERSION_WORDS.intersection(re.findall(r"\w+", tail.casefold())):
        text = head
    text = _BRACKETS.sub(" ", text)
    featured = _FEATURING.search(text)
    if featured and text[: featured.start()].strip():
        text = text[: featured.start()]
    text = unicodedata.normalize("NFKD", text)
    text = "".join(c for c in text if not unicodedata.combining(c)).casefold()
    text = text.replace("&", " and ")
    return " ".join(re.sub(r"[^\w]+", " ", text).split())


def learn_list(
    top: list[Track], recent: list[Track], songs: Iterable[dict[str, Any]]
) -> list[dict[str, Any]]:
    """One entry per distinct piece, best first, with the library song it matches when there is one.

    A piece ranks by how high it sits in the top tracks and how often it was played recently. A library song
    matches when the titles agree after `normalise` and the song has no artist or shares one with the track."""
    library: dict[str, list[dict[str, Any]]] = {}
    for song in songs:
        library.setdefault(normalise(str(song["title"])), []).append(song)
    entries: dict[tuple[str, str], dict[str, Any]] = {}

    def entry(track: Track) -> dict[str, Any] | None:
        title = normalise(track.title)
        if not title:
            return None
        key = (title, normalise(track.artists[0]) if track.artists else "")
        if key not in entries:
            entries[key] = {
                "title": track.title,
                "artists": list(track.artists),
                "top_rank": None,
                "recent_plays": 0,
                "score": 0.0,
                "song_id": _match(title, track.artists, library),
            }
        return entries[key]

    for rank, track in enumerate(top, start=1):
        found = entry(track)
        if found is not None and found["top_rank"] is None:
            found["top_rank"] = rank
            found["score"] += (len(top) - rank + 1) / max(len(top), 1)
    for track in recent:
        found = entry(track)
        if found is not None:
            found["recent_plays"] += 1
            found["score"] += 0.5
    ordered = sorted(entries.values(), key=lambda e: (e["song_id"] is None, -e["score"], e["title"]))
    for item in ordered:
        item["score"] = round(item["score"], 3)
    return ordered


def _match(title: str, artists: tuple[str, ...], library: dict[str, list[dict[str, Any]]]) -> str | None:
    wanted = {normalise(a) for a in artists}
    for song in library.get(title, []):
        artist = song.get("artist")
        if not artist or normalise(str(artist)) in wanted:
            return str(song["id"])
    return None


class SpotifyStore:
    def __init__(self, pool: Pool, box: TokenBox) -> None:
        self._pool = pool
        self._box = box

    def new_state(self, user_id: UUID) -> str:
        state = new_state()
        with self._pool.connection() as conn:
            conn.execute("DELETE FROM integration_states WHERE expires_at < now()")
            conn.execute(
                "INSERT INTO integration_states (state_hash, user_id, provider, expires_at)"
                " VALUES (%s, %s, %s, now() + make_interval(secs => %s))",
                (state_hash(state), user_id, PROVIDER, STATE_SECONDS),
            )
        return state

    def take_state(self, state: str, user_id: UUID) -> bool:
        """Spends the state when it was made for this account. A second use, an expired state, a made-up one or one
        made for another account gives False. Another account's state is left alone."""
        with self._pool.connection() as conn:
            row = conn.execute(
                "DELETE FROM integration_states WHERE state_hash = %s AND provider = %s AND user_id = %s"
                " RETURNING expires_at > now() AS live",
                (state_hash(state), PROVIDER, user_id),
            ).fetchone()
        return row is not None and bool(row["live"])

    def save(self, user_id: UUID, tokens: Tokens) -> None:
        with self._pool.connection() as conn:
            self._write(conn, user_id, tokens)

    def _write(self, conn: Any, user_id: UUID, tokens: Tokens) -> None:
        conn.execute(
            "INSERT INTO integration_accounts (user_id, provider, access_enc, refresh_enc, scope, expires_at)"
            " VALUES (%s, %s, %s, %s, %s, %s) ON CONFLICT (user_id, provider) DO UPDATE SET"
            " access_enc = EXCLUDED.access_enc, refresh_enc = EXCLUDED.refresh_enc, scope = EXCLUDED.scope,"
            " expires_at = EXCLUDED.expires_at, refreshed_at = now()",
            (
                user_id,
                PROVIDER,
                self._box.seal(user_id, "access", tokens.access),
                self._box.seal(user_id, "refresh", tokens.refresh),
                tokens.scope,
                tokens.expires_at,
            ),
        )

    def load(self, user_id: UUID) -> Tokens | None:
        with self._pool.connection() as conn:
            row = conn.execute(
                "SELECT access_enc, refresh_enc, scope, expires_at FROM integration_accounts"
                " WHERE user_id = %s AND provider = %s",
                (user_id, PROVIDER),
            ).fetchone()
        return None if row is None else self._open(user_id, row)

    def renew(self, user_id: UUID, used_access: str, renew: Any) -> Tokens:
        """Refreshes under a lock on the account's row. Spotify may rotate refresh tokens, so two requests that
        both found the token expired must not both spend the same refresh token: the second one waits, then finds
        the access token already replaced and uses the new one.

        The cost: the lock and one pool connection are held while Spotify answers, up to the 15 s outbound
        deadline. Only an account whose token is due holds one. Each account gets at most 60 learn lists an
        hour, so with the pool's 10 connections ten accounts refreshing at the same moment against a stalled
        Spotify would make other requests wait. Releasing the connection would need a lock outside the database,
        which replicas of the server would not share. Two of them could then spend one refresh token."""
        with self._pool.connection() as conn, conn.transaction():
            row = conn.execute(
                "SELECT access_enc, refresh_enc, scope, expires_at FROM integration_accounts"
                " WHERE user_id = %s AND provider = %s FOR UPDATE",
                (user_id, PROVIDER),
            ).fetchone()
            if row is None:
                raise NotLinked("Spotify is not linked to this account")
            stored = self._open(user_id, row)
            if stored.access != used_access and stored.expires_at - EXPIRY_MARGIN > datetime.now(UTC):
                return stored
            renewed: Tokens = renew(stored.refresh)
            self._write(conn, user_id, renewed)
            return renewed

    def _open(self, user_id: UUID, row: dict[str, Any]) -> Tokens:
        return Tokens(
            self._box.open(user_id, "access", bytes(row["access_enc"])),
            self._box.open(user_id, "refresh", bytes(row["refresh_enc"])),
            row["expires_at"],
            row["scope"],
        )

    def status(self, user_id: UUID) -> dict[str, Any] | None:
        with self._pool.connection() as conn:
            row: dict[str, Any] | None = conn.execute(
                "SELECT access_enc, refresh_enc, scope, expires_at, linked_at FROM integration_accounts"
                " WHERE user_id = %s AND provider = %s",
                (user_id, PROVIDER),
            ).fetchone()
        if row is None:
            return None
        try:
            self._open(user_id, row)
        except Unreadable:
            # SECRET_KEY changed since the link. Saying linked would promise a learn list that cannot come, but the
            # row stays: the old key may come back. A new link replaces it
            return None
        return row

    def unlink(self, user_id: UUID) -> bool:
        with self._pool.connection() as conn, conn.transaction():
            conn.execute(
                "DELETE FROM integration_states WHERE user_id = %s AND provider = %s", (user_id, PROVIDER)
            )
            return (
                conn.execute(
                    "DELETE FROM integration_accounts WHERE user_id = %s AND provider = %s",
                    (user_id, PROVIDER),
                ).rowcount
                == 1
            )

    def songs(self, user_id: UUID) -> list[dict[str, Any]]:
        with self._pool.connection() as conn:
            return conn.execute(
                "SELECT id, title, artist FROM songs WHERE owner_id = %s ORDER BY created_at, id", (user_id,)
            ).fetchall()


class SpotifyService:
    def __init__(self, store: SpotifyStore, api: SpotifyApi, client_id: str, client_secret: str) -> None:
        self.store = store
        self.api = api
        self._id = client_id
        self._secret = client_secret

    def link(self, user_id: UUID, state: str, code: str, redirect_uri: str) -> Tokens:
        """Finishes a link for the signed-in account. Only that account's own state is accepted."""
        if not self.store.take_state(state, user_id):
            raise NotLinked("the link has expired, was used already or was started by another account")
        tokens = self.api.exchange(code, redirect_uri, self._id, self._secret)
        self.store.save(user_id, tokens)
        return tokens

    def _fresh(self, user_id: UUID, tokens: Tokens) -> Tokens:
        return self.store.renew(
            user_id, tokens.access, lambda refresh: self.api.refresh(refresh, self._id, self._secret)
        )

    def learn_list(self, user_id: UUID) -> list[dict[str, Any]]:
        try:
            return self._learn_list(user_id)
        except Unreadable as error:
            # the key may only be wrong for now, so nothing is deleted. A new link replaces the row
            raise NotLinked(f"{error}, link Spotify again") from error
        except (GrantEnded, ScopeRefused) as error:
            # Spotify will not take the grant again: access removed at Spotify or a refresh that came back with other
            # scopes. The link goes, so the status says unlinked and the person links again
            self.store.unlink(user_id)
            raise NotLinked(f"{error}, link Spotify again") from error

    def _learn_list(self, user_id: UUID) -> list[dict[str, Any]]:
        tokens = self.store.load(user_id)
        if tokens is None:
            raise NotLinked("Spotify is not linked to this account")
        if tokens.expires_at - EXPIRY_MARGIN <= datetime.now(UTC):
            tokens = self._fresh(user_id, tokens)
        listening = self.api.listening(tokens.access)
        if listening is None:
            # Spotify can end a token early, so one refresh is tried before giving up
            listening = self.api.listening(self._fresh(user_id, tokens).access)
            if listening is None:
                raise GrantEnded("Spotify no longer accepts this link")
        top, recent = listening
        return learn_list(top, recent, self.store.songs(user_id))
