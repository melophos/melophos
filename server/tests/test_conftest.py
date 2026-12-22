"""The suite's own fixtures: a test marked `no_clean` never sets up a database and every other test starts from empty
tables."""

import psycopg
import pytest


@pytest.mark.no_clean
def test_a_test_marked_no_clean_does_not_ask_for_the_database(request):
    # the clean-up runs for every test, so if it asked for the database a module that needs none would set one up,
    # or reach whatever Postgres answers on the default port
    assert "database_url" not in request.fixturenames


def test_an_ordinary_test_may_leave_rows_behind(database_url):
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("INSERT INTO rate_events (bucket) VALUES ('left behind')")


def test_the_next_ordinary_test_starts_from_empty_tables(database_url):
    with psycopg.connect(database_url) as conn:
        assert conn.execute("SELECT count(*) FROM rate_events").fetchone()[0] == 0
