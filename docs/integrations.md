# Integrations

Every integration is optional and stays off until its settings are filled in `server/deploy/.env`. Each section says what the server does today and what still needs a real account or a real device to prove.

## Spotify

Builds a learn list from what the user actually listens to. It stays off until `SPOTIFY_CLIENT_ID` is set.

- **Scopes requested:** `user-top-read` and `user-read-recently-played`. Nothing else. Spotify must grant exactly those two: a missing one or anything more and the server stores nothing.
- **What is used:** track titles and artists from the top tracks (medium term, 50) and the 50 most recent plays. Audio never comes from Spotify.
- **Setup:** create an app in the Spotify developer dashboard, set its redirect URI to the address of the Studio page you link from, with no `#` part (for the Studio on this machine `http://127.0.0.1:5173/`), put the same address in `SPOTIFY_REDIRECT_URI` and fill `SPOTIFY_CLIENT_ID` and `SPOTIFY_CLIENT_SECRET`. With an id set the server refuses to start while the secret is missing, shorter than 16 characters or a placeholder. The secret is Spotify's, so its variety is not checked.

> [!IMPORTANT]
> Spotify takes a redirect address over plain http only on a loopback address written as a number with a port, such as `http://127.0.0.1:5173/` or `http://[::1]:5173/`. It refuses `localhost`. Anything else must be https, so a Studio on a LAN address such as `http://192.168.1.20:5173/` will not work. The server refuses to start with a redirect address that breaks this rule.

| Route | Auth | Answers |
| --- | --- | --- |
| `GET /api/v1/integrations/spotify` | account | 200 `{configured, linked, scope, linked_at}` |
| `GET /api/v1/integrations/spotify/authorise` | account | 200 `{url}` to send the browser to. 20 in any hour. 503 when Spotify is not configured |
| `POST /api/v1/integrations/spotify/finish` | account | Body `{state, code}` from the Studio page Spotify sent the browser back to. 200 `{linked: true, scope}`. 400 when the state has expired, was used already or was made for another account. 400 also when Spotify did not grant exactly the two scopes. 422 a state over 100 or a code over 1024 characters. 429 after 20 in an hour. 502 Spotify did not answer. 503 not configured |
| `GET /api/v1/integrations/spotify/callback` | public | Retired. A plain 410 page that says to finish in the Studio. It reads nothing from the address |
| `GET /api/v1/integrations/spotify/learn-list` | account | 200 `{items}`: each piece with `title`, `artists`, `top_rank`, `recent_plays`, `score` and the `song_id` of the matching library song or `null`. Matched pieces come first. 60 in any hour. 409 not linked, including when the link has just been dropped (see below). 502 Spotify did not answer |
| `DELETE /api/v1/integrations/spotify` | account | 204. The tokens are deleted |

How a link is kept safe:

- the authorise address carries a random state (256 bits) and asks Spotify to show its page every time, even to someone who approved before. Only the state's hash is stored, bound to the account that asked, for 10 minutes and for one use
- Spotify sends the browser back to the Studio, which sends the state and the code to the finish route with the account's own sign-in. The server spends the state only for the account it was made for. So a person tricked into opening someone else's authorise address gets a refusal. Their listening is never linked to the other account
- the code is exchanged with the server's own client secret and every call goes to Spotify's two fixed hosts through the same checks as webhooks: public addresses only, the connection made to a checked address (each in turn, IPv4 first, within one deadline), no redirects followed and a 2 MiB cap on the reply
- the access and refresh tokens are sealed with AES-256-GCM under a key derived from `SECRET_KEY`, bound to the account and the kind of token. A token about to expire is refreshed before use and a token Spotify ends early is refreshed once. A refresh holds a lock on the account's row, so two requests at once never spend the same refresh token
- a library song matches a piece when the titles agree after accents, case, bracketed parts, a version suffix after the last " - " ("Remastered 2011", "Live") and featured artists are set aside and the song has no artist or shares one with the track

The link is dropped and the status says unlinked when Spotify will not take it again: Spotify no longer accepts the refresh token or a refresh comes back with other scopes. The person links again from the Studio.

If `SECRET_KEY` changed since the link, the stored tokens cannot be opened. The status then says unlinked and the learn list answers 409, but nothing is deleted: with the old key back the link works again. A new link from the Studio replaces it.

A token refresh holds the account's row lock and one database connection while Spotify answers, for up to 15 seconds. The pool has 10 connections, so only many accounts refreshing at once against a stalled Spotify would make other requests wait. The lock stays in the database so that replicas of the server never spend one refresh token twice.

> [!IMPORTANT]
> Unlinking in MELOPHOS deletes the tokens on this server only. It does not end the grant at Spotify. To end it there, remove the app under Manage apps in the Spotify account settings.

> [!NOTE]
> Every self-hosted server uses its own Spotify app, so there is no shared client id to rate-limit or revoke. Spotify limits apps in development mode to people the app's owner adds by hand, which suits a personal or family server.

Tested against a local stand-in for Spotify's hosts. A run against a real Spotify app is still to do.

## WLED

Makes room lights react to playing. The server asks for a colour by pitch class, so the same note always asks for the same colour. It asks for a brightness of twice the velocity with a floor of 8. What the lights show also depends on the controller's own settings, see [the two paths](#why-the-two-paths-look-different-on-a-stock-wled) below.

Set `WLED_HOST` to the controller's address on your local network, for example `192.168.1.50` or `wled.lan:80`. Today the lights switch on when a session starts and off when it ends, through WLED's JSON API. A port in `WLED_HOST` is the controller's web port. DDP always goes to port 4048. The lights get their own short queue, so a slow or unplugged controller never holds up Home Assistant's events.

A name in `WLED_HOST` is looked up once when the server starts. The address it gave is kept until the next start. If the name does not resolve then, the server logs a warning and runs without lights until it is restarted. Give the controller a fixed address with a DHCP reservation on your router, so the name and the address never change under the server.

Where the server may send is a deliberate choice. Webhooks refuse the local network on purpose. WLED lives there, so `WLED_HOST` may point at a private address (`10/8`, `172.16/12`, `192.168/16`, `fc00::/7`) or loopback and nothing else. Link-local addresses (which include cloud metadata at `169.254.169.254`), carrier-grade NAT, multicast and public addresses are refused and the server will not start with one. Only the operator sets it, never an account.

The server also has a DDP encoder and a UDP sender for the realtime stream, sent to port 4048: version 1 headers, 8-bit RGB (`0x0B`), the default output (`1`), a sequence of 1 to 15 that goes up by one a packet, push on the last packet of a frame and frames over 480 pixels split into packets of whole pixels, up to 4 096 pixels. A DDP frame carries the colour already scaled by the brightness and rounded half up as `(c * b + 127) / 255`. A note-off clears it. The hub's encoder makes the same bytes from the same input: both are checked against the shared vectors in `firmware/test/data/wled_vectors.txt` and against packets written out from the [DDP specification](http://www.3waylabs.com/ddp/). To see both paths on real lights:

```sh
docker compose run --rm server python -m app.integrations.wled --host 192.168.1.50
```

It plays a C major scale over the JSON API and then over DDP, then holds the last DDP note for 5 seconds. If that note goes out after about 2.5 seconds, the refresh below is not reaching the controller.

While a frame has any light lit, the sender sends it again every 0.8 seconds, so even with one refresh lost the next lands inside WLED's timeout. WLED leaves realtime mode 2.5 seconds after the last packet it gets (its default timeout) and goes back to its own effect, so without the refresh a held note would go dark. A cleared frame is sent once and not repeated, so the lights return to WLED's own state about 2.5 seconds after the last note ends.

> [!IMPORTANT]
> Per-note colour within 50 ms is not reachable from the server. Hubs send notes in batches every 250 ms, so a note waits up to 250 ms on the hub before the server even sees it. [Issue #188](https://github.com/melophos/melophos/issues/188) tracks the choice between the hub sending the light stream itself and per-note messages. The latency has not been measured with real lights.

### Why the two paths look different on a stock WLED

A stock WLED 16.0.1 treats the two paths differently, so the same note does not look the same over both:

- it multiplies DDP data by its own master brightness unless **Force max brightness** is on (Config, Sync Interfaces, Realtime). That is off by default and the default brightness is 128, so a DDP frame shows at about half the brightness the server asked for
- it gamma corrects colours set through the JSON API (**Use Gamma correction for color** in Config, LED & Hardware, on by default) but not realtime data (**Disable realtime gamma correction** in Sync Interfaces, ticked by default). The half-strength parts of the pitch colours, such as the green in C sharp, come out much weaker over JSON than over DDP

For the two paths to match as closely as they can, turn on **Force max brightness** and turn off **Use Gamma correction for color**. Both paths are then linear. WLED still applies the JSON brightness with its own rounding, so a dim note may differ by a step. Turning colour gamma off also changes how WLED's own effects look. Velocity sets the brightness the server asks for, not exactly what the lights show.

> [!NOTE]
> Waiting for a real controller: these settings and the refresh have not been checked on real lights yet.

## Home Assistant

Home Assistant reads session start and end from the MQTT broker on a login of its own. Set `HOME_ASSISTANT_MQTT_USERNAME` and `HOME_ASSISTANT_MQTT_PASSWORD` (the broker must be on). The server creates that login when it starts. The login is for the operator's own Home Assistant only: anyone with it sees when every hub on the server starts and stops a session.

In Home Assistant, add the MQTT integration with the broker's address and that user name and password. Then, under the integration's broker options, set **Client ID** to the same value as `HOME_ASSISTANT_MQTT_USERNAME`. The broker accepts this login only with that client id, so it can never connect under the server's or a hub's client id and push that connection off. Home Assistant picks a random client id unless it is set. The broker then refuses the login.

The name must be one of its own. The server refuses to start when it is the same as `MQTT_USERNAME` or `MQTT_ADMIN_USERNAME`, starts with `MQTT_USERNAME` and a hyphen (the server's own logins) or starts with `hub-` or `melophos-admin-`. It also refuses to reuse a broker login that already exists with any other role.

The login is read-only. It may subscribe to `melophos/events/#` and `homeassistant/#`, read only the event and discovery topics the server writes and publish only Home Assistant's own `homeassistant/status`. It cannot see a hub's notes or publish as a hub or as the server. The server publishes with a separate login, bound to its own client id, that can write only those two kinds of topic and only discovery under the `melophos` node id. On every start the server removes any rule these two roles hold beyond that list.

| Topic | Payload |
| --- | --- |
| `melophos/events/<device_id>/session` | `{"event": "session.started", "session_id": "...", "device_id": "hub-..."}` and the same with `session.finished` |
| `homeassistant/binary_sensor/melophos/<device_id>_practising/config` | Discovery for a "Practising" sensor that is on while a session runs |
| `homeassistant/event/melophos/<device_id>_session/config` | Discovery for a "Session" event entity that fires on each start and end |

Each paired hub appears as a device named by its id, never by a name an account chose. The broker keeps no retained messages, so the server sends discovery when it connects, again when Home Assistant announces itself online (at most once every 30 seconds) and before a hub's first event. That first event waits until 2 seconds after the hub's discovery, so Home Assistant has made the entities before it arrives. The practising sensor shows unknown after a Home Assistant restart until the next session starts or ends. A session uploaded whole over HTTP sends only `session.finished`.

What can be lost without a trace:

- an event raised while the relay is reconnecting to the database. The relay waits 5 seconds before it tries again. Events in that gap are gone
- an event raised while the server restarts, since the database's notifications go only to a listener that is connected
- events queued in the server's memory while the broker is away. They are kept without a limit and lost if the server stops first

A lost `session.finished` would leave the practising sensor on, so it turns unavailable 6 hours after the last event it got. A session longer than that shows unavailable until it ends.

Automations can react to a session starting or finishing, for example dimming the room lights when practice begins. With several accounts on one server, Home Assistant sees the sessions of every hub on it.

Tested against the real Mosquitto image in the server's compose file. A run with a real Home Assistant is still to do.

## Remote lessons

A teacher and a student connect their browsers peer to peer and the server only relays the WebRTC offer, answer and ICE candidates between them. Nothing said in a room is stored.

1. The teacher calls `POST /api/v1/rooms` (account) and gets a `room_id`, a `join_token` and the `socket_path`. An account may have 3 rooms open and make 20 in any hour. Every attempt counts towards the 20, including one refused because 3 are already open.
2. The Studio's link for the student is `#/room/<room_id>/<join_token>`. Both sit after `#`, so the browser never sends them to a server in a request or a Referer header.
3. Both connect to `WS /api/v1/rooms/{room_id}/ws` and send `{"type": "hello", "token": "..."}` within 5 seconds: the teacher's own sign-in token or the student's join token. Neither is ever put in a URL. A hello may be 1024 bytes. After 20 refused sign-in tokens in a minute from one address to one room, that address cannot sign in to that room for the rest of the minute, the owner included. A token that opens the room never counts. Each room keeps its own count, so guesses aimed at one room never lock a teacher on the same network out of another. Each seat may join 6 times a minute.
4. After that only `offer`, `answer`, `candidate` and `bye` are passed to the other side, each with `from`. A message may be 16 KiB and each person may send 40 in any 10 seconds. The count belongs to the seat, so leaving and joining again does not reset it. Anything else closes the connection.

A room ends when the teacher leaves. While a seat is empty it also ends after 10 minutes with no message: a teacher waiting alone or a student waiting alone times out. Once both people are in, the idle limit stops, because two browsers talking peer to peer send the server nothing and that quiet is a lesson going well. A room ends 30 minutes after it was made if the teacher has not joined, even with the student waiting in it. Every room ends 4 hours after it was made whoever is in it, so a room with both seats filled cannot live for ever.

> [!IMPORTANT]
> Rooms live in one server process's memory. Run the server with a single worker: with more, the two people can land on different workers and the 3-open and 1000-total caps apply to each process separately. A restart or redeploy ends every room and both people have to join again.

> [!IMPORTANT]
> The server limits the size of a hello and a message after the WebSocket layer has read the frame. Uvicorn accepts frames up to 16 MiB and compresses by default, so the server's start command needs `--ws-max-size 32768 --ws-per-message-deflate false` to stop a caller holding memory before the hello is checked.

`WEBRTC_STUN_URLS`, `WEBRTC_TURN_URLS`, `WEBRTC_TURN_USERNAME` and `WEBRTC_TURN_CREDENTIAL` are handed to both browsers. All are blank by default, so the server never points browsers at a third party unless the operator chooses one. Without them only peers on the same network can connect. The TURN username and credential are fixed and given to everyone who joins a room, so anyone who has joined once can use the TURN relay until the operator changes them. Use a pair made only for this.

Tested with two test clients through the server. No call has run between two real browsers through the Studio. Lessons between two hubs on different networks and the latency figure need real devices too.

## Webhooks

Each account can register webhook endpoints in the Studio or through `POST /api/v1/webhooks`. When `SESSION_WEBHOOK_URL` and `SESSION_WEBHOOK_SECRET` are set the server also posts every finished session on the server to that one address. Each delivery is JSON:

```json
{
  "event": "session.finished",
  "session_id": "4f6c...",
  "device_id": "hub-01",
  "profile_id": "piano-88",
  "started_at": "2026-09-30T18:00:00+00:00",
  "end_reason": "message",
  "summary": {
    "duration_ms": 1800000,
    "notes_played": 2140,
    "unique_notes": 41,
    "most_played_note": 60,
    "mean_velocity": 72.4,
    "notes_per_minute": 71.3
  }
}
```

`end_reason` is `quiet` for a session the server closed after 6 hours without its end message. If that message still arrives, the session is posted again with `end_reason` `message`.

Each delivery is signed with a secret that belongs to the endpoint, so a receiver can tell it came from the server and was not changed or replayed. The headers, the rule for checking a signature and a worked example are in the [server README](https://github.com/melophos/server#webhooks). A failed delivery is tried up to 6 times with growing waits and an endpoint that keeps failing is switched off and says so. Addresses must be `https` and public: the server refuses any that point at the local network.
This is the simplest way to show practice on an external dashboard, a personal site or a chat channel.
