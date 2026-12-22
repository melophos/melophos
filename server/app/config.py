"""Settings read from the environment, see deploy/.env.example."""

import ipaddress
import math
import os
from dataclasses import dataclass, field
from pathlib import Path
from urllib.parse import unquote, urlsplit


def _split(value: str) -> list[str]:
    return [item.strip() for item in value.split(",") if item.strip()]


def _flag(name: str) -> bool:
    return os.getenv(name, "").strip().lower() in {"1", "true", "yes", "on"}


def _whole(name: str, default: str) -> int:
    """A whole-number setting. A value that is not one stops the process with a message naming the setting."""
    raw = os.getenv(name, default).strip()
    try:
        return int(raw)
    except ValueError:
        raise ValueError(f"{name} must be a whole number") from None


# the ranges the audio settings are held to. A value outside them stops the server and the worker at start
AUDIO_MAX_MIB_RANGE = (1, 200)
AUDIO_STUCK_MINUTES_RANGE = (10, 1440)


@dataclass(frozen=True)
class Settings:
    database_url: str = field(default_factory=lambda: os.getenv("DATABASE_URL", ""))
    # the database owner's address, used only to apply migrations. DATABASE_URL then names a limited role that can
    # read and write its tables and nothing else. Empty means migrations use DATABASE_URL, which suits development
    migrations_url: str = field(default_factory=lambda: os.getenv("MIGRATIONS_DATABASE_URL", ""))
    cors_origins: list[str] = field(
        default_factory=lambda: _split(os.getenv("CORS_ORIGINS", "http://localhost:5173"))
    )
    spotify_client_id: str = field(default_factory=lambda: os.getenv("SPOTIFY_CLIENT_ID", ""))
    spotify_redirect_uri: str = field(default_factory=lambda: os.getenv("SPOTIFY_REDIRECT_URI", ""))
    spotify_client_secret: str = field(default_factory=lambda: os.getenv("SPOTIFY_CLIENT_SECRET", ""))
    # the WLED controller on the local network (host or host:port). Set by the operator only, never by an account
    wled_host: str = field(default_factory=lambda: os.getenv("WLED_HOST", ""))
    # a read-only broker login for Home Assistant: session events and discovery, nothing else
    home_assistant_mqtt_username: str = field(
        default_factory=lambda: os.getenv("HOME_ASSISTANT_MQTT_USERNAME", "")
    )
    home_assistant_mqtt_password: str = field(
        default_factory=lambda: os.getenv("HOME_ASSISTANT_MQTT_PASSWORD", "")
    )
    # ICE servers handed to both sides of a remote lesson. Empty means none, so nothing calls a third party
    webrtc_stun_urls: list[str] = field(default_factory=lambda: _split(os.getenv("WEBRTC_STUN_URLS", "")))
    webrtc_turn_urls: list[str] = field(default_factory=lambda: _split(os.getenv("WEBRTC_TURN_URLS", "")))
    webrtc_turn_username: str = field(default_factory=lambda: os.getenv("WEBRTC_TURN_USERNAME", ""))
    webrtc_turn_credential: str = field(default_factory=lambda: os.getenv("WEBRTC_TURN_CREDENTIAL", ""))
    session_webhook_url: str = field(default_factory=lambda: os.getenv("SESSION_WEBHOOK_URL", ""))
    session_webhook_secret: str = field(default_factory=lambda: os.getenv("SESSION_WEBHOOK_SECRET", ""))
    # signs stored secrets and pairing codes, so it must be long and never leave the server
    secret_key: str = field(default_factory=lambda: os.getenv("SECRET_KEY", ""))
    # how many reverse proxies sit in front of the server, so the client address is read from the right
    # place in X-Forwarded-For. 0 means the socket address is used and the header is ignored
    # X-Forwarded-For is believed only when the direct peer is one of these networks (the proxy), so a caller that
    # reaches the server directly cannot choose its own address
    trusted_proxy_cidrs: list[str] = field(
        default_factory=lambda: _split(
            os.getenv(
                "TRUSTED_PROXY_CIDRS", "127.0.0.0/8,::1/128,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,fc00::/7"
            )
        )
    )
    trusted_proxy_hops: int = field(default_factory=lambda: int(os.getenv("TRUSTED_PROXY_HOPS", "0")))
    migrations_dir: str = field(default_factory=lambda: os.getenv("MIGRATIONS_DIR", ""))
    # development and tests only: lets webhooks reach loopback and private addresses
    webhook_allow_private: bool = field(default_factory=lambda: _flag("WEBHOOK_ALLOW_PRIVATE"))
    # mqtt ingestion stays off while MQTT_HOST is empty
    mqtt_host: str = field(default_factory=lambda: os.getenv("MQTT_HOST", ""))
    mqtt_port: int = field(default_factory=lambda: int(os.getenv("MQTT_PORT", "1883")))
    # each server process needs an instance name of its own. The broker login and client id are built from it and the
    # broker keeps the process's queue under them
    # processes in one group share the hub traffic. The default is right for every real deployment
    mqtt_group: str = field(default_factory=lambda: os.getenv("MQTT_GROUP", "melophos-server"))
    mqtt_session_expiry: int = field(
        default_factory=lambda: int(os.getenv("MQTT_SESSION_EXPIRY", str(7 * 24 * 3600)))
    )
    mqtt_instance: str = field(default_factory=lambda: os.getenv("MQTT_INSTANCE", "main"))
    # false for a maintenance run (`docker compose run server ...`) that must not take ingest over
    ingest_enabled: bool = field(
        default_factory=lambda: os.getenv("INGEST_ENABLED", "true").lower() != "false"
    )
    mqtt_username: str = field(default_factory=lambda: os.getenv("MQTT_USERNAME", ""))
    mqtt_password: str = field(default_factory=lambda: os.getenv("MQTT_PASSWORD", ""))
    mqtt_admin_username: str = field(default_factory=lambda: os.getenv("MQTT_ADMIN_USERNAME", ""))
    mqtt_admin_password: str = field(default_factory=lambda: os.getenv("MQTT_ADMIN_PASSWORD", ""))
    allow_signup: bool = field(default_factory=lambda: os.getenv("ALLOW_SIGNUP", "true").lower() != "false")
    # auto asks the kernel whether the clock is synchronised. true or false override it (see app/clock.py)
    clock_sync: str = field(default_factory=lambda: os.getenv("CLOCK_SYNC", "auto").strip().lower() or "auto")
    # argon2id cost. The defaults are the OWASP minimum, tests lower them so the suite stays fast
    argon2_memory_kib: int = field(default_factory=lambda: int(os.getenv("ARGON2_MEMORY_KIB", "19456")))
    argon2_time_cost: int = field(default_factory=lambda: int(os.getenv("ARGON2_TIME_COST", "2")))
    # development only: lets the server start with the simple stand-in scorer when the engine is not installed
    allow_stand_in_scorer: bool = field(default_factory=lambda: _flag("ALLOW_STAND_IN_SCORER"))
    # false once migrations are run by their own one-shot service, as in the compose file
    run_migrations: bool = field(
        default_factory=lambda: os.getenv("RUN_MIGRATIONS", "true").lower() != "false"
    )
    # development only: lets the server start on a database login with more rights than it needs
    allow_privileged_database: bool = field(default_factory=lambda: _flag("ALLOW_PRIVILEGED_DATABASE"))
    metrics_token: str = field(default_factory=lambda: os.getenv("METRICS_TOKEN", ""))
    # the interactive API pages (/docs, /redoc) and /openapi.json. Handy in development. A public server can switch
    # them off with API_DOCS=false, so the full route list is not handed to every visitor
    api_docs: bool = field(
        default_factory=lambda: (
            os.getenv("API_DOCS", "true").strip().lower() not in {"0", "false", "no", "off"}
        )
    )
    # object storage for audio imports: a MinIO or other S3-compatible store the operator runs, since the stack does not
    # include one. Audio import stays off while S3_ENDPOINT is empty. The recording is removed from the bucket once its
    # import has finished
    s3_endpoint: str = field(default_factory=lambda: os.getenv("S3_ENDPOINT", "").strip())
    s3_bucket: str = field(default_factory=lambda: os.getenv("S3_BUCKET", "melophos-imports").strip())
    s3_access_key: str = field(default_factory=lambda: os.getenv("S3_ACCESS_KEY", ""))
    s3_secret_key: str = field(default_factory=lambda: os.getenv("S3_SECRET_KEY", ""))
    s3_region: str = field(default_factory=lambda: os.getenv("S3_REGION", "us-east-1").strip())
    # the largest audio upload. Only the audio route gets this, every other route keeps the 8 MiB body cap
    audio_max_mib: int = field(default_factory=lambda: _whole("AUDIO_MAX_MIB", "40"))
    # the transcription model the worker runs. Empty keeps audio import off. No model ships yet, see song-import.md
    audio_transcriber: str = field(default_factory=lambda: os.getenv("AUDIO_TRANSCRIBER", "").strip().lower())
    # an audio import still running after this long was lost with its worker and is failed
    audio_stuck_minutes: int = field(default_factory=lambda: _whole("AUDIO_STUCK_MINUTES", "60"))

    @property
    def audio_enabled(self) -> bool:
        return bool(self.s3_endpoint and self.audio_transcriber)

    @property
    def audio_max_bytes(self) -> int:
        # held to AUDIO_MAX_MIB_RANGE by check_audio at start, so no value is changed here without a word
        return self.audio_max_mib * 1024 * 1024


def get_settings() -> Settings:
    return Settings()


# the words the example file and the documents use for a value that must be replaced
PLACEHOLDERS = (
    "change-me",
    "changeme",
    "generate-a-long",
    "replace-me",
    "your-secret",
    "example-secret",
)


def _entropy(text: str) -> float:
    counts = {c: text.count(c) for c in set(text)}
    return -sum(n / len(text) * math.log2(n / len(text)) for n in counts.values())


def weak_secret(
    value: str, minimum: int, published: frozenset[str] = frozenset(), *, ours: bool = True
) -> str | None:
    """Why a secret is not acceptable or None. A published value is any value the example file or a document shows.
    A secret another service issued (`ours=False`) is checked for length and placeholders only: its variety is
    theirs to choose and a real one can look plain."""
    lowered = value.lower()
    if len(value) < minimum:
        return f"shorter than {minimum} characters"
    if value in published or any(word in lowered for word in PLACEHOLDERS):
        return "is a placeholder or an example value that is public"
    if ours and (len(set(value)) < 10 or _entropy(value) < 3.5):
        return "has too little variety to be random"
    return None


def published_values() -> frozenset[str]:
    """Every value the example file ships, so copying it unchanged is caught even if the words change."""
    configured = os.getenv("ENV_EXAMPLE_PATH")
    path = Path(configured) if configured else Path(__file__).resolve().parents[1] / "deploy" / ".env.example"
    if not path.is_file():
        return frozenset()
    values = set()
    for line in path.read_text().splitlines():
        if "=" in line and not line.lstrip().startswith("#"):
            values.add(line.split("=", 1)[1].strip())
    return frozenset(v for v in values if v)


def redirect_problem(uri: str) -> str | None:
    """Spotify takes plain http only on a loopback address written as a number with a port. Anything else must be https.
    It refuses `localhost` and a redirect address may not carry a # part."""
    parts = urlsplit(uri)
    if parts.fragment or "#" in uri:
        return "may not have a # part"
    if parts.scheme == "https" and parts.hostname:
        return None
    if parts.scheme == "http" and parts.hostname in ("127.0.0.1", "::1") and parts.port:
        return None
    return (
        "must be https. Plain http works only on 127.0.0.1 or [::1] with a port (Spotify refuses localhost)"
    )


def check_audio(settings: Settings) -> list[str]:
    """What is wrong with the audio import settings, each naming its setting. Checked at start by both processes,
    so the server never opens an upload route the worker cannot serve."""
    from .objects import check_store_settings

    problems = []
    for name, value, (low, high) in (
        ("AUDIO_MAX_MIB", settings.audio_max_mib, AUDIO_MAX_MIB_RANGE),
        ("AUDIO_STUCK_MINUTES", settings.audio_stuck_minutes, AUDIO_STUCK_MINUTES_RANGE),
    ):
        if not low <= value <= high:
            problems.append(f"{name} must be from {low} to {high}")
    if settings.s3_endpoint:
        problems += check_store_settings(settings.s3_endpoint, settings.s3_bucket, settings.s3_region)
    if settings.audio_transcriber:
        # the models live with the worker. Importing the registry loads no model, only the names
        from worker.jobs import TRANSCRIBERS

        if settings.audio_transcriber not in TRANSCRIBERS:
            known = ", ".join(sorted(TRANSCRIBERS)) or "none yet"
            problems.append(
                f"AUDIO_TRANSCRIBER names a model this build does not have (it has {known}), leave it empty"
            )
    return problems


def check_secrets(settings: Settings) -> None:
    """Refuse to start with a missing, short, guessable or published secret or an audio setting out of range. The
    message names each setting."""
    published = published_values()
    problems = []
    checks = [("SECRET_KEY", settings.secret_key, 32, True)]
    if settings.mqtt_host:
        checks += [
            ("MQTT_PASSWORD", settings.mqtt_password, 16, True),
            ("MQTT_ADMIN_PASSWORD", settings.mqtt_admin_password, 16, True),
        ]
    if settings.session_webhook_url:
        checks.append(("SESSION_WEBHOOK_SECRET", settings.session_webhook_secret, 16, True))
    if settings.spotify_client_id:
        checks.append(("SPOTIFY_CLIENT_SECRET", settings.spotify_client_secret, 16, False))
        if not settings.spotify_redirect_uri:
            problems.append(
                "SPOTIFY_CLIENT_ID needs SPOTIFY_REDIRECT_URI, the Studio page address set in the Spotify app"
            )
        else:
            why = redirect_problem(settings.spotify_redirect_uri)
            if why:
                problems.append(f"SPOTIFY_REDIRECT_URI {why}")
    if settings.home_assistant_mqtt_username:
        if not settings.mqtt_host:
            problems.append(
                "HOME_ASSISTANT_MQTT_USERNAME needs MQTT_HOST, the broker Home Assistant reads from"
            )
        checks.append(("HOME_ASSISTANT_MQTT_PASSWORD", settings.home_assistant_mqtt_password, 16, True))
        name = settings.home_assistant_mqtt_username
        taken = {settings.mqtt_username, settings.mqtt_admin_username} - {""}
        # the ingest and events logins are <MQTT_USERNAME>-<instance>..., hubs are hub-... and the admin clients
        # melophos-admin-... The name is also the login's client id, so any of these would collide
        prefixes = ("hub-", "melophos-admin-") + (
            (f"{settings.mqtt_username}-",) if settings.mqtt_username else ()
        )
        if name in taken or name.startswith(prefixes):
            problems.append(
                "HOME_ASSISTANT_MQTT_USERNAME must be a name of its own, not the server's, the admin's or a hub's"
                " login"
            )
    if settings.s3_endpoint:
        checks.append(("S3_SECRET_KEY", settings.s3_secret_key, 16, True))
        if not settings.s3_access_key:
            problems.append("S3_ACCESS_KEY is needed when S3_ENDPOINT is set")
    for name, value, minimum, ours in checks:
        why = weak_secret(value, minimum, published, ours=ours)
        if why:
            problems.append(f"{name} {why}")
    if settings.trusted_proxy_hops > 0 and not settings.trusted_proxy_cidrs:
        problems.append("TRUSTED_PROXY_HOPS needs TRUSTED_PROXY_CIDRS, the address the proxy connects from")
    # every request with a limit reads these, so a bad one found here stops the start instead of failing each request
    for cidr in settings.trusted_proxy_cidrs:
        try:
            ipaddress.ip_network(cidr, strict=False)
        except ValueError:
            problems.append(f"TRUSTED_PROXY_CIDRS has {cidr!r}, which is not an address or a network")
    for name, url in (
        ("DATABASE_URL", settings.database_url),
        ("MIGRATIONS_DATABASE_URL", settings.migrations_url),
    ):
        parts = urlsplit(url) if url else None
        if parts and parts.password and (parts.hostname or "") not in ("127.0.0.1", "localhost", "::1"):
            why = weak_secret(unquote(parts.password), 16, published)
            if why:
                problems.append(f"the password in {name} {why}")
    # generate-env.sh can make the server's own secrets. The object store's keys come from the store itself
    store_keys = [p for p in problems if p.startswith(("S3_SECRET_KEY", "S3_ACCESS_KEY"))]
    hint = (
        ". Run deploy/generate-env.sh to make .env with random values"
        if len(store_keys) < len(problems)
        else ""
    )
    if store_keys:
        hint += ". S3_ACCESS_KEY and S3_SECRET_KEY are the keys your object store gave you"
    problems += check_audio(settings)
    if problems:
        raise RuntimeError("refusing to start: " + "; ".join(problems) + hint)
