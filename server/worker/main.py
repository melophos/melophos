"""Worker entry point: `python -m worker.main`.

Webhook delivery, song import, session scoring and the tidy-up each run in a loop of their own, so a slow receiver
or a long import can never delay the others and a loop that raises is logged and carries on.
"""

import logging
import os
import signal
import threading
import time
from collections.abc import Callable
from contextlib import suppress
from pathlib import Path
from types import FrameType

from app.accounts import AccountStore
from app.broker import DynsecBroker, reconcile
from app.commands import CommandStore
from app.config import check_secrets, get_settings
from app.db import Pool, check_least_privilege, make_pool
from app.objects import S3Config, S3Store, StorageError
from app.scoring import ScoreRunner, choose_scorer
from app.security import RateLimiter
from app.store import finishing_store
from app.webhooks import Dispatcher, SecretBox

from .jobs import (
    audio_healthy,
    choose_transcriber,
    fail_stuck,
    fail_waiting_audio,
    process_next,
    process_next_audio,
    purge_finished_audio,
    purge_orphaned_audio,
    sweep_temp_copies,
)

log = logging.getLogger("melophos.worker")

HEARTBEAT_LOOPS = ("webhooks", "imports", "scoring")
# loops that touch their own heartbeat from inside their work, because one round can take minutes
SELF_BEATING = ("audio",)
IDLE_SECONDS = 2.0
TIDY_EVERY = 3600.0


def heartbeat(name: str, directory: Path | None = None) -> None:
    """Touch a file for this loop, so the container's health check can see that every loop is still going round."""
    base = directory or Path(os.getenv("WORKER_HEARTBEAT_DIR", "/tmp"))
    with suppress(OSError):
        (base / f"melophos-worker-{name}").touch()


def worker_is_alive(directory: Path | None = None, max_age: float = 60.0, audio: bool | None = None) -> bool:
    """True when each loop has gone round within `max_age` seconds: the three always there and the audio loop when
    audio import is on. The tidy-up runs hourly and is not part of this."""
    base = directory or Path(os.getenv("WORKER_HEARTBEAT_DIR", "/tmp"))
    if audio is None:
        audio = get_settings().audio_enabled
    now = time.time()
    for name in HEARTBEAT_LOOPS + (SELF_BEATING if audio else ()):
        try:
            if now - (base / f"melophos-worker-{name}").stat().st_mtime > max_age:
                return False
        except OSError:
            return False
    return True


def loop(
    name: str, work: Callable[[], bool], stop: threading.Event, once: bool, idle: float = IDLE_SECONDS
) -> None:
    """Run `work` until stopped. It returns True when it found something, so the loop goes straight on."""
    while not stop.is_set():
        if name in HEARTBEAT_LOOPS:
            heartbeat(name)
        try:
            busy = work()
        except Exception:
            log.exception("%s loop failed, carrying on", name)
            busy = False
        if once:
            return
        if not busy:
            stop.wait(idle)


def build_loops(
    pool: Pool, once: bool = False, stop: threading.Event | None = None
) -> list[tuple[str, Callable[[], bool], float]]:
    settings = get_settings()
    dispatcher = Dispatcher(
        pool, SecretBox(settings.secret_key), allow_private=settings.webhook_allow_private
    )
    scores = ScoreRunner(pool, choose_scorer(settings.allow_stand_in_scorer))
    accounts = AccountStore(pool, settings.secret_key)
    limiter = RateLimiter(pool)
    commands = CommandStore(pool)
    sessions = finishing_store(pool)
    broker = (
        DynsecBroker(
            settings.mqtt_host, settings.mqtt_port, settings.mqtt_admin_username, settings.mqtt_admin_password
        )
        if settings.mqtt_host and settings.mqtt_admin_username
        else None
    )

    objects = (
        S3Store(
            S3Config(
                settings.s3_endpoint,
                settings.s3_bucket,
                settings.s3_access_key,
                settings.s3_secret_key,
                settings.s3_region,
            )
        )
        if settings.s3_endpoint
        else None
    )
    transcriber = choose_transcriber(settings.audio_transcriber) if settings.audio_enabled else None

    def webhooks() -> bool:
        report = dispatcher.run_once()
        return bool(report.delivered + report.retrying + report.failed)

    def imports() -> bool:
        return process_next(pool)

    def audio() -> bool:
        assert objects is not None and transcriber is not None
        # a loop with too many transcriptions it could not stop goes quiet, so the health check restarts the worker
        if not audio_healthy():
            log.error("transcriptions that were given up on are still running, waiting for a restart")
            return False
        heartbeat("audio")
        return process_next_audio(
            pool,
            objects,
            transcriber,
            settings.audio_max_bytes,
            time_limit=settings.audio_stuck_minutes * 60,
            stop=stop,
            beat=lambda: heartbeat("audio"),
        )

    def scoring() -> bool:
        report = scores.run_once()
        return bool(report.scored + report.retrying + report.failed)

    def tidy() -> bool:
        accounts.purge_unclaimed()
        sessions.close_quiet()
        limiter.purge()
        accounts.purge_expired()
        commands.purge()
        fail_stuck(pool, settings.audio_stuck_minutes)
        if broker is not None:
            reconcile(broker, accounts.broker_logins_due())
        if transcriber is None:
            # no audio loop runs, so recordings still queued would wait for ever
            fail_waiting_audio(pool)
        if objects is not None:
            # last and on its own, so a store that is down never holds up the rest of the tidy-up
            try:
                purge_finished_audio(pool, objects)
                purge_orphaned_audio(pool, objects)
            except StorageError as error:
                log.warning("stored recordings not tidied this time: %s", error)
        return False

    loops = [
        ("webhooks", webhooks, IDLE_SECONDS),
        ("imports", imports, IDLE_SECONDS),
        ("scoring", scoring, IDLE_SECONDS),
        ("tidy", tidy, TIDY_EVERY),
    ]
    if objects is not None and transcriber is not None:
        # a loop of its own, so one transcription never holds MIDI imports up. It touches its heartbeat while the
        # model runs. The model has AUDIO_STUCK_MINUTES at most
        loops.append(("audio", audio, IDLE_SECONDS))
    return loops


def run(once: bool = False) -> None:
    settings = get_settings()
    check_secrets(settings)
    if not settings.allow_privileged_database:
        check_least_privilege(settings.database_url)
    pool = make_pool(settings.database_url, max_size=8)
    pool.open(wait=True, timeout=10)
    stop = threading.Event()
    # copies of recordings a killed worker left behind. Nothing of this worker is transcribing yet
    if sweep_temp_copies():
        log.info("removed copies of recordings left by a worker that stopped mid-transcription")

    def on_signal(_signum: int, _frame: FrameType | None) -> None:
        stop.set()

    if threading.current_thread() is threading.main_thread():
        signal.signal(signal.SIGTERM, on_signal)
        signal.signal(signal.SIGINT, on_signal)
    threads = [
        threading.Thread(target=loop, args=(name, work, stop, once, idle), name=f"worker-{name}")
        for name, work, idle in build_loops(pool, once, stop)
    ]
    try:
        for t in threads:
            t.start()
        for t in threads:
            t.join()
    finally:
        stop.set()
        pool.close()


def main() -> None:
    logging.basicConfig(level=os.getenv("LOG_LEVEL", "INFO"))
    print("melophos worker ready")
    run()


if __name__ == "__main__":
    main()
