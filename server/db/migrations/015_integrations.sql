-- Spotify tokens are sealed with AES-256-GCM like webhook secrets, so the plain columns of 001 go.
-- This step cannot be undone: it removes every row of every provider. SQL cannot seal a plain token (the key comes
-- from SECRET_KEY in the server) and the sealed columns are NOT NULL, so no row could be kept. It is safe because no
-- release before this one has any code that writes to this table, so there is nothing to lose. Anyone with a row
-- from a hand edit links Spotify again
DELETE FROM integration_accounts;
ALTER TABLE integration_accounts DROP COLUMN access_token;
ALTER TABLE integration_accounts DROP COLUMN refresh_token;
ALTER TABLE integration_accounts ADD COLUMN access_enc bytea NOT NULL;
ALTER TABLE integration_accounts ADD COLUMN refresh_enc bytea NOT NULL;
ALTER TABLE integration_accounts ADD COLUMN scope text NOT NULL;
ALTER TABLE integration_accounts ADD COLUMN linked_at timestamptz NOT NULL DEFAULT now();
ALTER TABLE integration_accounts ADD COLUMN refreshed_at timestamptz NOT NULL DEFAULT now();
ALTER TABLE integration_accounts ALTER COLUMN expires_at SET NOT NULL;

-- the state of a linking attempt. Only a hash is kept, so a copy of the database cannot finish anyone's link.
-- Each one is used once and lives ten minutes
CREATE TABLE integration_states (
    state_hash bytea PRIMARY KEY,
    user_id    uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
    provider   text NOT NULL,
    expires_at timestamptz NOT NULL
);
CREATE INDEX integration_states_user ON integration_states (user_id);

-- session start and end as a notification, so the server can tell Home Assistant without storing anything. Both
-- the HTTP route and MQTT ingest pass through here. A session uploaded whole only ever finishes
CREATE OR REPLACE FUNCTION melophos_session_notify() RETURNS trigger LANGUAGE plpgsql
SET search_path = public AS $$
BEGIN
    IF TG_OP = 'INSERT' AND NEW.ended_at IS NULL THEN
        PERFORM pg_notify('melophos_session_events', json_build_object(
            'event', 'session.started', 'session_id', NEW.id, 'device_id', NEW.device_id)::text);
    ELSIF (TG_OP = 'INSERT' AND NEW.ended_at IS NOT NULL)
        OR (TG_OP = 'UPDATE' AND OLD.ended_at IS NULL AND NEW.ended_at IS NOT NULL) THEN
        PERFORM pg_notify('melophos_session_events', json_build_object(
            'event', 'session.finished', 'session_id', NEW.id, 'device_id', NEW.device_id)::text);
    END IF;
    RETURN NULL;
END $$;

CREATE TRIGGER practice_sessions_notify AFTER INSERT OR UPDATE OF ended_at ON practice_sessions
    FOR EACH ROW EXECUTE FUNCTION melophos_session_notify();
