# Server tests

The tests use a real Postgres with TimescaleDB and a real Mosquitto from a throwaway compose file. Nothing is faked.

```bash
docker compose -p melophos-server -f tests/infra/compose.yml up -d --build --wait
pytest
docker compose -p melophos-server -f tests/infra/compose.yml down -v
```

The compose file uses its own project name, ports 25432 and 21883 on the loopback address and no volumes. The suite creates a database with a random name on that server and drops it at the end. It refuses a server that is not on this machine, that uses port 5432 or that `DATABASE_URL` points at and it never drops a database whose name does not start with `melophos_test_`.

| File | Covers |
| --- | --- |
| `test_safety.py` | The guards that keep the suite away from a development database |
| `test_migrations.py` | Each migration runs once and is recorded, a second run does nothing, a changed or failing one is handled. The undo of `017_quiet_sessions.sql` gives the old schema back |
| `test_sessions.py`, `test_persistence.py`, `test_pagination.py` | The session API, restarts, stable pages and cursors |
| `test_query_plans.py` | The list and event queries on 100 000 sessions and 1 000 000 events, with their plans |
| `test_accounts.py` | Sign-up, sign-in, revocation, hash counts, sign-in rate limits |
| `test_pairing.py` | Pairing codes, single use, expiry, guess limits, credentials stored hashed |
| `test_route_access.py` | Every registered route is classified and its label is true |
| `test_isolation.py` | Account B asking for account A's things by id |
| `test_quiet_sessions.py` | Sessions whose end message never came: closed after 6 quiet hours, a late message taken, the race with the tidy-up and the rules a closed session keeps |
| `test_mqtt.py`, `test_ingest.py` | Topic and payload validation, bad payloads, replays, each hub's allowance of messages and of session messages and the one log line for a hub's refusals |
| `test_broker.py` | The real broker's rules: a hub publishes only under its own id |
| `test_mqtt_e2e.py` | The simulator, the broker, the server and the database end to end |
| `test_webhooks.py` | Payload, signature, retries, switching off, address checks, redirects |
| `test_midi.py`, `test_midi_fuzz.py`, `fuzz_midi.py` | The MIDI reader on good and hostile files and the fuzzer |
| `test_hands.py` | The hand split on labelled files and the difficulty rating |
| `test_songs.py` | The song API and worker and correcting the hand split |
| `test_scoring.py` | Scoring off the request path: slow, failing and refused engines, retries and refusing to start with the stand-in |
| `test_scoring_parity.py` | The stand-in scorer gives the figures of the engine's plain scorer (`score`) on the same inputs, run through the real engine module |
| `test_upkeep.py` | The hourly tidy-up, rehashing a password at sign-in, the user agent cut, CORS refusing an unlisted origin and exposing `Retry-After` to a listed one, a foreign `song_id` and the worker's loops |
| `test_conftest.py` | The suite's own fixtures: a `no_clean` test sets up no database and every other test starts from empty tables |
| `test_wled_mapping.py` | A note's WLED colour sectors and the brightness floor |
| `test_limits_and_deletion.py`, `test_floods_and_broker_upgrade.py` | Parallel races, shared addresses, quotas, deletion, pairing floods, spraying, readiness, broker upgrade, counters and a hub's backlog stored whole after an outage |
| `test_instances_and_hashing.py` | Ingest instances and the lock, first sign-in under a spray, the hash gate, health checks, pairing places for known addresses |
| `test_app_role.py` | The limited role and the non-superuser owner, the upgrade of an old install and the start-up rights check, with roles of their own |
| `test_rate_windows.py` | Sliding windows: no double burst at a boundary for sign-in, pairing guesses, uploads and sign-up |
| `test_stats.py`, `test_health.py`, `test_integrations.py`, `test_profiles.py` | Summaries, health and metrics, integrations and instrument profiles |
| `test_backup_restore.py` | `backup.sh` and `restore.sh` against a real TimescaleDB under project names that carry the run's process id. Two runs at once never share a stack. Every step of a restore is made to fail and the running database must be left as it was |
| `test_merge_images.py` | The release's merge step (`.github/scripts/merge-images.sh`) against a real local registry with tiny images: it signs only the index it made and stops when a tag moves |
| `test_release.py` | The signed images, the pinned compose file, the one-command install against a local web server, the lock files, the Dockerfile and every workflow's pins, timeouts and rights |
| `test_verify_release.py` | The release gate (`.github/scripts/verify-release.sh`): the tag, the commit, CI and the version must all agree |
| `test_secrets.py`, `test_clock.py`, `test_claimant.py`, `test_safety_flag.py` | No example secret is accepted, the clock told to hubs and the start-up check, what a hub is shown of the account that claimed it and a safety test that is skipped being loud |
| `test_rooms.py` | Remote lesson rooms with two real WebSocket clients through the relay |
| `test_audio_import.py`, `test_video_import.py` | The audio import's route, worker and progress and the video import prototype (skipped without the `video` extra) |
| `test_session_events.py`, `test_spotify.py`, `test_wled.py` | Session events to Home Assistant through the real broker, the Spotify link against a local fake and the WLED note mapping and senders |
| `test_protocol_doc.py` | Every example in `docs/protocol.md` passes the server's models, the documented limits match the code and the hub's broker refusal line is the one the document quotes |
