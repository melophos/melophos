# Migrations

| File | Change |
| --- | --- |
| `001_initial_schema.sql` | Users, devices, instruments, songs, practice sessions, note events (hypertable), recordings and integration accounts |
| `002_session_storage.sql` | Stored summaries, optional device owner, the keyset indexes and the event position |
| `003_accounts.sql` | Sign-ins, device credentials, pairing codes and rate limit counters |
| `004_mqtt_ingest.sql` | Session references, the hub status columns and the replay state |
| `005_webhooks.sql` | Webhook endpoints and the delivery queue |
| `006_song_library.sql` | Song metadata, stored files and notes with their hand |
| `007_scoring_limits_hands.sql` | Scoring state and the engine's figures, sliding-window rate events and correctable hands |
| `008_broker_and_limits.sql` | Broker login flag, ticketed rate events and the pairing requester |
| `009_known_addresses.sql` | Known addresses, a foreign key from deliveries to sessions and the stored-events counter with its triggers |
| `010_score_hands.sql` | The engine's `late`, `hands`, `played_expected` and `played_accuracy` and puts earlier scored sessions back in the queue |
| `011_counter_protection.sql` | A floor under the stored-events counter and security-definer triggers, so only the triggers move it |
| `012_clock_unsynced.sql` | A flag on a session received while the server's clock was not synchronised |
| `013_unsure.sql` | The `unsure` count of the engine's third verdict. Puts every scored session back in the queue to be scored again |
| `014_audio_import.sql` | Import progress, the time the uploader confirmed their right to a recording (required for audio and video) and a queue index by kind |
| `015_integrations.sql` | Sealed Spotify tokens, linking states and the session start and end notification |
| `016_object_deletions.sql` | Recordings waiting to be removed from object storage, written by a trigger when a song with a stored recording is deleted |
| `017_quiet_sessions.sql` | When each session last had a message and what ended it (`message` or `quiet`), the index the tidy-up reads and one webhook delivery for each way a session ends. It can be undone with the statements at the end of the file, which `test_migrations.py` runs |
| `018_hub_commands.sql` | Profile commands relayed to a hub over MQTT: the id, the command word, the expiry and the hub's reply |

Name new files with the next three-digit number and a short description, for example `007_add_song_tags.sql`.
