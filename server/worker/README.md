# Worker

Runs slow work away from the request path. It reads its queues from the database. Audio import also needs object storage, see [song import](../../docs/song-import.md).

| Job | What it does |
| --- | --- |
| Webhook delivery | Sends queued session webhooks with back-off, see the [server README](../README.md#webhooks) |
| Session scoring | Scores sessions that name a song with the engine, under a time limit, retrying twice before it gives up |
| Quiet sessions | Once an hour with the tidying: closes up to 100 sessions that have had no message for 6 hours, so a session whose end message never came is shown and can be deleted |
| MIDI import | Parses an uploaded `.mid` file, splits the hands, rates the difficulty and stores the notes |
| Audio import | Only when audio import is set up. Fetches a recording, transcribes it, writes progress, then splits, rates and stores the notes like MIDI and deletes the recording. A loop of its own with its own heartbeat, touched while the model runs. The model gets `AUDIO_STUCK_MINUTES` at most |
| Tidying | Once an hour: removes unclaimed pairings, rate limit rows over a day old, sign-ins a week past expiry or a month past revocation, addresses not seen for 90 days and finished webhook deliveries over 30 days old. It fails a MIDI import that has run for over 10 minutes or an audio import past `AUDIO_STUCK_MINUTES` (so within an hour after either) and fails recordings still queued while audio import is off. It removes broker logins the database no longer wants, deletes the recordings waiting in `object_deletions` and any recording over an hour old that no song points at |

| Import | Input | Method |
| --- | --- | --- |
| MIDI | `.mid`, `.midi` | Parsed directly, in this release |
| Audio | `.wav`, `.mp3`, `.flac` | A transcriber registered in `TRANSCRIBERS` in `jobs.py`. No model is installed yet, so it stays off |
| Video | `.mp4`, `.mkv`, `.webm` | A prototype in `video.py` behind the optional `video` extra. No route uses it and it is untested on real videos |

Run it with `python -m worker.main`. It stops on SIGTERM once each loop has finished its current job. A transcription is not waited for: its recording goes back in the queue for the next start.
