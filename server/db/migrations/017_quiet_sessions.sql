-- a session streamed over MQTT ends with its `session` message. When that message never comes (a hub that lost
-- power, a message the server refused) the hourly tidy-up closes the session once nothing has come for it in 6 hours,
-- so its notes are shown, counted against the account and can be deleted. last_message_at is when the server last
-- took a message for the session. end_reason says what closed it: its own message or the quiet
--
-- both columns come with a default, so the rows already there read it without being rewritten: an open session counts
-- its quiet from this upgrade and every ended session was closed by its own message
ALTER TABLE practice_sessions ADD COLUMN last_message_at timestamptz DEFAULT now();
ALTER TABLE practice_sessions ADD COLUMN end_reason text DEFAULT 'message' CHECK (end_reason IN ('message', 'quiet'));
ALTER TABLE practice_sessions ALTER COLUMN end_reason DROP DEFAULT;
UPDATE practice_sessions SET end_reason = NULL WHERE ended_at IS NULL;
ALTER TABLE practice_sessions ADD CONSTRAINT practice_sessions_end_reason_set
    CHECK ((ended_at IS NULL) = (end_reason IS NULL));

-- whatever writes ended_at, the reason follows it. A session ended without one was closed by its own message, as
-- every session was before this change. A session opened again has none
CREATE FUNCTION melophos_session_end_reason() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.ended_at IS NULL THEN
        NEW.end_reason := NULL;
    ELSIF NEW.end_reason IS NULL THEN
        NEW.end_reason := 'message';
    END IF;
    RETURN NEW;
END $$;

CREATE TRIGGER practice_sessions_end_reason BEFORE INSERT OR UPDATE OF ended_at, end_reason ON practice_sessions
    FOR EACH ROW EXECUTE FUNCTION melophos_session_end_reason();

-- the tidy-up reads only open sessions, the longest quiet first
CREATE INDEX practice_sessions_quiet ON practice_sessions (last_message_at) WHERE ended_at IS NULL;

-- a session closed in the quiet and then by its own message finishes twice, so an endpoint gets one delivery for each
-- way the session ended
ALTER TABLE webhook_deliveries ADD COLUMN end_reason text NOT NULL DEFAULT 'message'
    CHECK (end_reason IN ('message', 'quiet'));
ALTER TABLE webhook_deliveries DROP CONSTRAINT webhook_deliveries_endpoint_id_session_id_key;
ALTER TABLE webhook_deliveries ADD CONSTRAINT webhook_deliveries_once UNIQUE (endpoint_id, session_id, end_reason);

-- to undo it, run these in one transaction. A server from before it then runs as it did. What is lost is which
-- sessions the tidy-up closed and, for a session that finished twice, the delivery of its first finish:
-- undo: DROP TRIGGER practice_sessions_end_reason ON practice_sessions;
-- undo: DROP FUNCTION melophos_session_end_reason();
-- undo: DROP INDEX practice_sessions_quiet;
-- undo: ALTER TABLE practice_sessions DROP COLUMN end_reason, DROP COLUMN last_message_at;
-- undo: DELETE FROM webhook_deliveries q USING webhook_deliveries m WHERE q.end_reason = 'quiet'
-- undo:     AND m.end_reason = 'message' AND m.endpoint_id = q.endpoint_id AND m.session_id = q.session_id;
-- undo: ALTER TABLE webhook_deliveries DROP CONSTRAINT webhook_deliveries_once, DROP COLUMN end_reason;
-- undo: ALTER TABLE webhook_deliveries ADD CONSTRAINT webhook_deliveries_endpoint_id_session_id_key
-- undo:     UNIQUE (endpoint_id, session_id);
-- undo: DELETE FROM schema_migrations WHERE name = '017_quiet_sessions.sql';
