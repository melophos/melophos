"""Reading from a test WebSocket with a time limit. The test client's own receive waits for ever, so a server that
stays silent would hang the run instead of failing the test."""

import json
import threading
from typing import Any

import pytest

WITHIN = 60.0


def next_message(socket: Any, within: float = WITHIN) -> dict[str, Any]:
    """The next thing the server sends, read from a thread so the wait can end."""
    got: list[Any] = []

    def read() -> None:
        try:
            got.append(socket.receive())
        except BaseException as error:  # handed to the test below
            got.append(error)

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    reader.join(within)
    if not got:
        pytest.fail(f"the server neither closed the connection nor sent anything for {within} seconds")
    if isinstance(got[0], BaseException):
        raise got[0]
    message: dict[str, Any] = got[0]
    return message


def next_json(socket: Any, within: float = WITHIN) -> Any:
    """The next JSON message. A close instead fails the test with its code."""
    message = next_message(socket, within)
    if message["type"] == "websocket.close":
        pytest.fail(f"the server closed the connection with {message.get('code')} instead of answering")
    return json.loads(message["text"])


def closed_with(socket: Any, within: float = WITHIN) -> int:
    """The close code of the next thing the server does. A message instead fails the test at once."""
    message = next_message(socket, within)
    if message["type"] != "websocket.close":
        pytest.fail(f"the server sent {message} instead of closing the connection")
    return int(message.get("code", 1000))
