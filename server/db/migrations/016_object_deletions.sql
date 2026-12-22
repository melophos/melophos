-- Issue 30: recordings waiting to be removed from object storage. A song's row is the only other record of where its
-- recording is, so the key is written here in the same transaction that deletes the row, by the trigger below. That
-- covers deleting a song, deleting an account (whose songs go with it) and any other path. The worker's hourly
-- tidy-up removes each recording and then its row here. The upload route also writes a key here before it stores a
-- recording, due an hour later. It removes the key once the song's row exists, so an upload that fails part way
-- is tidied too.
CREATE TABLE object_deletions (
    object_key text PRIMARY KEY,
    due_at timestamptz NOT NULL DEFAULT now(),
    attempts integer NOT NULL DEFAULT 0,
    last_tried_at timestamptz
);

-- the tidy-up takes the keys tried least recently first, so keys the store keeps refusing never hold up the rest
CREATE INDEX object_deletions_next ON object_deletions (last_tried_at NULLS FIRST, due_at);

CREATE FUNCTION melophos_song_object_deleted() RETURNS trigger LANGUAGE plpgsql
SET search_path = public AS $$
BEGIN
    INSERT INTO object_deletions (object_key) VALUES (OLD.object_key)
    ON CONFLICT (object_key) DO UPDATE SET due_at = LEAST(object_deletions.due_at, excluded.due_at);
    RETURN NULL;
END $$;

CREATE TRIGGER songs_object_deleted AFTER DELETE ON songs
    FOR EACH ROW WHEN (OLD.object_key IS NOT NULL) EXECUTE FUNCTION melophos_song_object_deleted();
