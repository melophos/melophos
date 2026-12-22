import shutil
from pathlib import Path

import psycopg
import pytest

from app.db import MigrationError, migrate, migrations_dir

from .conftest import scratch_database

pytestmark = pytest.mark.no_clean


@pytest.fixture()
def scratch_db():
    with scratch_database("melophos_test_mig_") as url:
        yield url


def recorded(url: str) -> list[str]:
    with psycopg.connect(url) as conn:
        return [r[0] for r in conn.execute("SELECT name FROM schema_migrations ORDER BY name")]


def test_every_migration_runs_once_and_is_recorded(scratch_db):
    first = migrate(scratch_db)
    assert first == sorted(p.name for p in migrations_dir().glob("[0-9]*.sql"))
    assert recorded(scratch_db) == first


def test_running_twice_changes_nothing(scratch_db):
    migrate(scratch_db)
    before = recorded(scratch_db)
    assert migrate(scratch_db) == []
    assert recorded(scratch_db) == before


def test_a_changed_applied_migration_is_refused(scratch_db, tmp_path: Path):
    shutil.copytree(migrations_dir(), tmp_path / "m")
    migrate(scratch_db, tmp_path / "m")
    first = next((tmp_path / "m").glob("001_*.sql"))
    first.write_text(first.read_text() + "\n-- edited later\n")
    with pytest.raises(MigrationError, match="changed after it was applied"):
        migrate(scratch_db, tmp_path / "m")


def test_a_failing_migration_leaves_no_partial_state(scratch_db, tmp_path: Path):
    shutil.copytree(migrations_dir(), tmp_path / "m")
    migrate(scratch_db, tmp_path / "m")
    (tmp_path / "m" / "999_broken.sql").write_text("CREATE TABLE half_done (x int); SELECT 1/0;")
    with pytest.raises(psycopg.errors.DivisionByZero):
        migrate(scratch_db, tmp_path / "m")
    with psycopg.connect(scratch_db) as conn:
        assert conn.execute("SELECT to_regclass('public.half_done')").fetchone()[0] is None
    assert "999_broken.sql" not in recorded(scratch_db)


def test_a_database_from_the_old_init_script_is_adopted(scratch_db, tmp_path: Path):
    # the compose file used to mount 001 into the container init folder, which ran it without a record
    with psycopg.connect(scratch_db, autocommit=True) as conn:
        conn.execute((migrations_dir() / "001_initial_schema.sql").read_text())  # type: ignore[arg-type]
    migrate(scratch_db)
    assert recorded(scratch_db)[0] == "001_initial_schema.sql"


def test_sessions_scored_before_the_hands_migration_go_back_in_the_queue(scratch_db, tmp_path: Path):
    shutil.copytree(migrations_dir(), tmp_path / "m")
    newest = tmp_path / "m" / "010_score_hands.sql"
    held_back = newest.read_text()
    newest.unlink()
    migrate(scratch_db, tmp_path / "m")  # an install as it was before the change
    with psycopg.connect(scratch_db, autocommit=True) as conn:
        conn.execute("INSERT INTO devices (id, name) VALUES ('hub-aaaaaaaaaa', 'h')")
        for state in ("scored", "pending", "none", "failed"):
            conn.execute(
                "INSERT INTO practice_sessions (device_id, profile_id, started_at, ended_at, score_state)"
                " VALUES ('hub-aaaaaaaaaa', 'p', now(), now(), %s)",
                (state,),
            )
        conn.execute("UPDATE practice_sessions SET accuracy = 0.5 WHERE score_state = 'scored'")
    newest.write_text(held_back)
    assert migrate(scratch_db, tmp_path / "m") == ["010_score_hands.sql"]
    with psycopg.connect(scratch_db) as conn:
        states = sorted(r[0] for r in conn.execute("SELECT score_state FROM practice_sessions"))
    assert states == [
        "failed",
        "none",
        "pending",
        "pending",
    ]  # the scored one is queued again, the rest are untouched


def test_the_quiet_sessions_migration_reads_old_rows_right_and_its_undo_gives_the_old_schema_back(
    scratch_db, tmp_path: Path
):
    shutil.copytree(migrations_dir(), tmp_path / "m")
    newest = tmp_path / "m" / "017_quiet_sessions.sql"
    held_back = newest.read_text()
    newest.unlink()
    migrate(scratch_db, tmp_path / "m")  # an install as it was before the change
    with psycopg.connect(scratch_db, autocommit=True) as conn:
        conn.execute("INSERT INTO devices (id, name) VALUES ('hub-aaaaaaaaaa', 'h')")
        conn.execute(
            "INSERT INTO practice_sessions (device_id, profile_id, started_at, ended_at)"
            " VALUES ('hub-aaaaaaaaaa', 'p', now() - interval '2 days', now() - interval '2 days')"
        )
        conn.execute(
            "INSERT INTO practice_sessions (device_id, session_ref, profile_id, started_at)"
            " VALUES ('hub-aaaaaaaaaa', 'open', 'p', now() - interval '2 days')"
        )
        upgraded_from = conn.execute("SELECT now()").fetchone()[0]
    newest.write_text(held_back)
    assert migrate(scratch_db, tmp_path / "m") == ["017_quiet_sessions.sql"]
    with psycopg.connect(scratch_db, autocommit=True) as conn:
        rows = conn.execute(
            "SELECT session_ref, end_reason, last_message_at >= %s FROM practice_sessions"
            " ORDER BY session_ref NULLS FIRST",
            (upgraded_from,),
        ).fetchall()
        # an ended session was closed by its message and an open one counts its quiet from the upgrade
        assert rows == [(None, "message", True), ("open", None, True)]
        # a session that finished in the quiet and then by its message has a delivery for each
        conn.execute(
            "INSERT INTO webhook_endpoints (id, url, secret_enc) VALUES (gen_random_uuid(), 'https://x.example', '')"
        )
        conn.execute(
            "UPDATE practice_sessions SET ended_at = now(), end_reason = 'quiet' WHERE session_ref = 'open'"
        )
        for reason in ("quiet", "message"):
            conn.execute(
                "INSERT INTO webhook_deliveries (endpoint_id, session_id, end_reason, payload)"
                " SELECT e.id, s.id, %s, '{}' FROM webhook_endpoints e, practice_sessions s"
                " WHERE s.session_ref = 'open'",
                (reason,),
            )
    undo = "\n".join(
        line.removeprefix("-- undo:") for line in held_back.splitlines() if line.startswith("-- undo:")
    )
    with psycopg.connect(scratch_db) as conn, conn.transaction():
        conn.execute(undo)
    with psycopg.connect(scratch_db) as conn:
        columns = {
            r[0]
            for r in conn.execute(
                "SELECT column_name FROM information_schema.columns"
                " WHERE table_name IN ('practice_sessions', 'webhook_deliveries')"
            )
        }
        constraint = conn.execute(
            "SELECT pg_get_constraintdef(oid) FROM pg_constraint"
            " WHERE conname = 'webhook_deliveries_endpoint_id_session_id_key'"
        ).fetchone()
        kept = conn.execute("SELECT count(*) FROM webhook_deliveries").fetchone()
    assert not {"end_reason", "last_message_at"} & columns
    assert constraint == ("UNIQUE (endpoint_id, session_id)",)
    assert kept == (1,)  # the delivery of the later finish
    assert "017_quiet_sessions.sql" not in recorded(scratch_db)
    # and the change applies again on top
    assert migrate(scratch_db, tmp_path / "m") == ["017_quiet_sessions.sql"]
