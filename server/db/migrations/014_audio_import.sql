-- Issue 30: audio import. The recording itself goes to object storage under songs.object_key (a column since 001)
-- and is removed once the import has finished, so only the notes stay. The worker reports how far a transcription has
-- gone in import_progress, which the Studio polls.

-- 0 to 100 while an audio import runs, 100 once it is ready. Empty for MIDI, which is parsed in one step
ALTER TABLE songs ADD COLUMN import_progress smallint CHECK (import_progress BETWEEN 0 AND 100);

-- when the uploader confirmed they have the right to use the recording. The route refuses an audio upload without it
-- and the database refuses one too, so no other path can store a recording without the confirmation
ALTER TABLE songs ADD COLUMN rights_confirmed_at timestamptz;
ALTER TABLE songs ADD CONSTRAINT songs_audio_rights
    CHECK (source_kind NOT IN ('audio', 'video') OR rights_confirmed_at IS NOT NULL);

-- the audio queue is claimed by kind, so the MIDI loop and the audio loop never wait on each other
CREATE INDEX songs_queue_kind ON songs (source_kind, created_at) WHERE import_state = 'queued';
