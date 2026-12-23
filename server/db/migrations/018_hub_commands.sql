-- profile commands the server relays to a hub over MQTT (app/commands.py, ADR 13 in docs/decisions.md). The server
-- makes the id and keeps the hub's reply here so whichever server process hears the reply on the shared
-- subscription stores it and any process can answer the Studio. Only the command word is kept, never the profile a
-- put carried. The hourly tidy-up removes rows after a day
CREATE TABLE hub_commands (
    id          text PRIMARY KEY CHECK (id ~ '^[A-Za-z0-9_-]{16,32}$'),
    device_id   text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    command     text NOT NULL CHECK (command IN ('list', 'switch', 'put', 'remove')),
    created_at  timestamptz NOT NULL DEFAULT now(),
    expires_at  timestamptz NOT NULL,
    answered_at timestamptz,
    reply       jsonb,
    CHECK ((answered_at IS NULL) = (reply IS NULL))
);

CREATE INDEX hub_commands_created ON hub_commands (created_at);
