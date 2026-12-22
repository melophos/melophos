from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from typing import Any

from fastapi import APIRouter, FastAPI, HTTPException, Request, Response
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import HTMLResponse
from pydantic import BaseModel, Field

from ..auth import AccountDep, LimiterDep, access
from ..config import Settings
from ..integrations import events, spotify

# each learn list costs two Spotify calls, so an account gets one a minute on average
LEARN_LISTS_PER_HOUR = 60
AUTHORISE_PER_HOUR = 20


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncIterator[None]:
    """Runs inside the app's own lifespan, so the pool is open and the broker roles exist by now."""
    relay = await run_in_threadpool(events.start_for, app)
    try:
        yield
    finally:
        if relay is not None:
            await run_in_threadpool(relay.stop)


router = APIRouter(prefix="/api/v1/integrations", tags=["integrations"], lifespan=lifespan)


def _settings(request: Request) -> Settings:
    settings: Settings = request.app.state.settings
    return settings


def spotify_service(request: Request) -> spotify.SpotifyService:
    """Made on first use, so a test can put a fake Spotify in `app.state.spotify_api` before that."""
    state = request.app.state
    service = getattr(state, "spotify", None)
    if service is None:
        settings = _settings(request)
        api = getattr(state, "spotify_api", None) or spotify.SpotifyApi()
        service = spotify.SpotifyService(
            spotify.SpotifyStore(state.pool, spotify.TokenBox(settings.secret_key)),
            api,
            settings.spotify_client_id,
            settings.spotify_client_secret,
        )
        state.spotify = service
    assert isinstance(service, spotify.SpotifyService)
    return service


def _configured(request: Request) -> Settings:
    settings = _settings(request)
    if not (settings.spotify_client_id and settings.spotify_client_secret and settings.spotify_redirect_uri):
        raise HTTPException(status_code=503, detail="Spotify is not configured on this server")
    return settings


@router.get("/spotify", **access("account"))
def spotify_status(request: Request, account: AccountDep) -> dict[str, Any]:
    settings = _settings(request)
    configured = bool(settings.spotify_client_id and settings.spotify_client_secret)
    row = spotify_service(request).store.status(account.id) if configured else None
    return {
        "configured": configured,
        "linked": row is not None,
        "scope": row["scope"].split() if row else [],
        "linked_at": row["linked_at"] if row else None,
    }


@router.get("/spotify/authorise", **access("account"))
def spotify_authorise(request: Request, account: AccountDep, limiter: LimiterDep) -> dict[str, str]:
    settings = _configured(request)
    if not limiter.hit(f"spotify-authorise:{account.id}", AUTHORISE_PER_HOUR, 3600):
        raise HTTPException(status_code=429, detail="too many link attempts, try again later")
    state = spotify_service(request).store.new_state(account.id)
    return {"url": spotify.authorise_url(settings.spotify_client_id, settings.spotify_redirect_uri, state)}


class SpotifyFinish(BaseModel):
    """What Spotify put on the Studio page's address. The Studio sends it with the account's own sign-in."""

    state: str = Field(min_length=1, max_length=spotify.MAX_STATE)
    code: str = Field(min_length=1, max_length=spotify.MAX_CODE)


@router.post("/spotify/finish", **access("account"))
def spotify_finish(
    request: Request, account: AccountDep, limiter: LimiterDep, body: SpotifyFinish
) -> dict[str, Any]:
    """Finishes a link. The state must be one this account asked for: a state from anyone else's authorise address
    is refused and left alone, so opening a stranger's address can never link a listening history to the stranger."""
    settings = _configured(request)
    if not limiter.hit(f"spotify-finish:{account.id}", AUTHORISE_PER_HOUR, 3600):
        raise HTTPException(status_code=429, detail="too many link attempts, try again later")
    try:
        tokens = spotify_service(request).link(
            account.id, body.state, body.code, settings.spotify_redirect_uri
        )
    except spotify.NotLinked as error:
        raise HTTPException(status_code=400, detail=str(error)) from error
    except spotify.ScopeRefused as error:
        raise HTTPException(
            status_code=400,
            detail="Spotify did not grant exactly the two listening scopes, nothing was stored",
        ) from error
    except spotify.SpotifyError as error:
        raise HTTPException(status_code=502, detail="Spotify did not answer as expected") from error
    return {"linked": True, "scope": tokens.scope.split()}


# the page a browser reached before links were finished in the Studio. It reads nothing from the address
_RETIRED_CALLBACK = (
    '<!DOCTYPE html><html lang="en-GB"><head><meta charset="utf-8"><title>Finish in the Studio</title></head>'
    "<body><main><h1>Finish linking Spotify in the Studio</h1><p>Nothing was linked. This server no longer"
    " finishes a Spotify link here. Its owner sets SPOTIFY_REDIRECT_URI to the Studio's page address, then you"
    " link Spotify again from the Studio while signed in.</p></main></body></html>"
)
PAGE_HEADERS = {
    "Cache-Control": "no-store",
    "Content-Security-Policy": "default-src 'none'; frame-ancestors 'none'",
    "X-Frame-Options": "DENY",
    "X-Content-Type-Options": "nosniff",
    "Referrer-Policy": "no-referrer",
}


@router.get("/spotify/callback", response_class=HTMLResponse, **access("public"))
def spotify_callback() -> HTMLResponse:
    return HTMLResponse(_RETIRED_CALLBACK, status_code=410, headers=PAGE_HEADERS)


@router.get("/spotify/learn-list", **access("account"))
def spotify_learn_list(request: Request, account: AccountDep, limiter: LimiterDep) -> dict[str, Any]:
    _configured(request)
    if not limiter.hit(f"spotify-learn:{account.id}", LEARN_LISTS_PER_HOUR, 3600):
        raise HTTPException(status_code=429, detail="too many learn lists this hour, try again later")
    try:
        items = spotify_service(request).learn_list(account.id)
    except spotify.NotLinked as error:
        raise HTTPException(status_code=409, detail=str(error)) from error
    except spotify.SpotifyError as error:
        raise HTTPException(status_code=502, detail="Spotify did not answer as expected") from error
    return {"items": items}


@router.delete("/spotify", status_code=204, **access("account"))
def spotify_unlink(request: Request, account: AccountDep) -> Response:
    spotify_service(request).store.unlink(account.id)
    return Response(status_code=204)
