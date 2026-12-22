# Integrations

Each integration stays off until its settings are present in the environment. Setup for each one is in [integrations.md](https://github.com/melophos/docs/blob/main/integrations.md).

| Module | What it does |
| --- | --- |
| `spotify.py` | Links a Spotify account with listening scopes only, keeps its tokens sealed and builds a learn list matched to the library |
| `fetch.py` | Outbound requests that need the reply body, with the same address checks as webhooks |
| `wled.py` | Turns notes into WLED light states and DDP frames with one colour per pitch class. Sends them to a controller on the local network |
| `events.py` | Relays session start and end to Home Assistant over MQTT and to WLED |
| `webhook.py` | Builds the payload posted when a session finishes and signs and verifies deliveries |
