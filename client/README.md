# MELOPHOS client

A Python client for the MELOPHOS server and `melophos-sim`, a hub simulator for building and testing without hardware.

> [!NOTE]
> This is a read-only copy published from [melophos/melophos](https://github.com/melophos/melophos). Open issues and pull requests there.

## Install

```bash
pip install -e .
```

## Simulator

Plays a C major scale up and down twice with human-like timing and velocity. A hub has an identity, so pair the simulator once first.

```bash
melophos-sim --pair --server http://localhost:8000
```

It prints a pairing code. Type the code into the Studio signed in to your account. It shows the account that claimed it, with most of the address hidden. The simulator saves its credential and the server it paired with to `~/.melophos-sim.json` and reuses it. The file is owner-only and written whole: a new copy is made beside it and moved into place, so a failed write leaves the old one intact. Saving needs write permission on the folder, because the save replaces the file. A copy left behind by a crash in the middle of a save is removed by a later save once it is a minute old. Anything other than a plain file at that path, such as a pipe, is refused when reading or saving. A link is refused when saving, since writing through it would put the secret wherever it points. A code that expires unused discards the saved identity. Pairing again over a saved credential is refused unless you add `--force`, since the old identity is lost. The wait lasts as long as the code is valid. A busy or unreachable server is waited out and a code typed in the last seconds still counts. Ctrl-C stops the wait and keeps the saved identity, so a code typed in afterwards still pairs it. When playing over HTTP the session goes to the server the credential was paired with: a different `--server` is refused unless you add `--force`, since that server would receive the device secret. Then play a session over HTTP or over MQTT:

```bash
melophos-sim --profile piano-88.json                           # to the server it paired with
melophos-sim --profile piano-88.json --mqtt localhost:1883     # status, notes every 250 ms, then the session
melophos-sim --profile piano-88.json --mqtt [::1]:1883         # an IPv6 broker goes in brackets
melophos-sim --profile piano-88.json --dry-run                 # print the session instead of sending it
melophos-sim --profile piano-88.json --seed 42                 # the same session every run
```

In MQTT mode each run counts as a new power-up, so its message counters start again and the server accepts it. A refused broker login stops the run at once. A broker that closes the connection or does not answer within 10 seconds is reported as such, not as a refused login. A notes message holds at most 1 000 events. The simulator sends at most one message every 110 ms, the pace `docs/protocol.md` asks of a hub, which stays under the server's average of 10 a second. Every event names `network` as its source. Plain `http://` to another machine and plain MQTT both print a warning, since the device secret would cross the network unencrypted. A proxy set in the environment is used only over `https://` to another machine. Over plain `http://` it would receive the device secret in clear, so it is skipped with a warning. A server on this machine is always reached directly. Ctrl-C while a session is on its way ends the run with exit code 130, since what reached the server cannot be known. A 401 (pair again) or a 429 (try again later) ends the run with a message. Profiles come from [melophos/profiles](https://github.com/melophos/profiles).

## Client

```python
from melophos_client import Client

client = Client("http://localhost:8000")
client.sign_in("me@example.com", "my long password")
for session in client.iter_sessions():
    print(session["started_at"], session["summary"]["notes_played"])
client.close()
```

A hub's calls use `Client(url, device_id=..., device_secret=...)` instead. `start_pairing()` gets an identity and a code, `claim(code)` is the owner's side and `post_session()` stores a session. `sessions(limit=...)` takes a limit of 1 or more and refuses anything lower with a `ValueError`.

## Checks

```bash
pip install -c constraints.txt -e ".[dev]"
ruff check . && ruff format --check . && mypy && pytest
```

`constraints.txt` pins every package the checks install, so a new release elsewhere cannot change a result. `tests/test_contract.py` checks the simulator's MQTT messages against the server's own models in `../server/app/mqtt.py` and the broker password against the example in `docs/protocol.md`, so it needs the whole repository.

## Licence

GNU Affero General Public License v3.0 or later, see [LICENSE](LICENSE).
