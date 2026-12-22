# Song import

A song in MELOPHOS is a list of timed notes, optionally split by hand. Songs come from three kinds of source.

| Source | How it is read | Status |
| --- | --- | --- |
| MIDI file | Parsed by the server, which keeps the notes in its song library. The Studio also reads a MIDI file in the browser and can send it to a linked server | Built in the server and the Studio |
| Audio (WAV, MP3, FLAC) | The server stores the recording in object storage and the worker hands it to a transcription model | The upload, storage, queue, progress and note conversion are built and tested with a fake model. No real model is installed, so audio import stays off |
| Tutorial video with falling notes | Computer vision reads which keys light up in each frame | A prototype in the worker, measured only on synthetic videos. No upload route. Real tutorial videos are untested |

The server reads a MIDI file within limits on its size and its number of notes and rejects a malformed file with a reason.

> [!WARNING]
> Only import material you have the right to use. MELOPHOS does not download from streaming or video sites. Transcriptions of copyrighted music are for personal practice only.

## Splitting hands

MIDI files from notation software often carry each hand on its own track or channel, which maps straight to left and right. The server's reader looks for track names that say which hand a track is. It falls back to the pitch of each track or channel and then to a moving boundary in pitch. Hands that overlap are the weak case, so the split is a first guess: the Studio lets the player correct any note's hand and undo every correction (`PUT /api/v1/songs/{id}/hands` and `POST /api/v1/songs/{id}/hands/reset`). Notes from a recording go through the same split.

## Audio

### What happens to a recording

1. A client sends the recording to `POST /api/v1/songs/audio?title=...&rights_confirmed=true` with its `Content-Type` (`audio/wav`, `audio/flac` or `audio/mpeg`) and the account's `Authorization: Bearer` header. The Studio has no audio upload yet. It sends MIDI files only.
2. The server refuses it unless `rights_confirmed` is sent once with exactly the value `true`. The database refuses an audio song without the time of that confirmation too, so no other path can store one.
3. The server checks that the first bytes match the type, streams the body to disk and puts it in object storage under `audio/<account>/<song>`. It answers 202 with the queued song. A body past the size limit is refused as it arrives, however it is sent. Nothing is stored.
4. The worker claims the oldest queued recording in a loop of its own, so a long transcription never holds up MIDI imports. It fetches the recording, runs the transcriber and writes how far it has gone as it goes, never past 0.99. The model gets `AUDIO_STUCK_MINUTES` at most and is then stopped and the import failed. If the store cannot be reached the recording goes back in the queue and is tried again.
5. The notes are checked against the same limits as a MIDI file, split into hands, rated for difficulty and stored. The song is then ready with a progress of 1.
6. The recording is deleted from storage once the import has finished, whether it worked or failed. Deleting the song deletes it too and stops its transcription. See [Recordings left behind](#recordings-left-behind) for a delete that fails.

Every song read (`GET /api/v1/songs/{id}` and the list) carries `progress` from 0 to 1. It is null while a MIDI file is being parsed, because that takes one step. `GET /api/v1/songs/{id}/progress` answers the song's `id`, `import_state` (queued, running, ready or failed), the same `progress` (null for MIDI until it is ready) and `import_error`. Polling every few seconds is enough. A failed import says why in words the uploader can act on.

### Limits

| Limit | Value |
| --- | --- |
| Largest recording | `AUDIO_MAX_MIB`, 40 MiB by default, from 1 to 200. Only this route gets it: every other route keeps the 8 MiB body cap |
| Recordings queued or running per account | 3 |
| Audio uploads per account | 10 an hour |
| Recordings the server receives at once | 4, from all accounts together. A fifth gets 503 with `Retry-After` |
| One transcription | `AUDIO_STUCK_MINUTES`, 60 by default, from 10 to 1440. The worker stops waiting for the model then and fails the import |
| A transcription lost with its worker | Failed by the hourly tidy-up, so within an hour after `AUDIO_STUCK_MINUTES`. A lost MIDI import is failed within an hour after 10 minutes |

A value outside these ranges, a malformed `S3_ENDPOINT` or `S3_BUCKET`, an empty `S3_REGION` or an `AUDIO_TRANSCRIBER` the build does not have stops the server and the worker at start with a message naming the setting. When the worker is stopped mid-transcription, the recording goes back in the queue.

### Turning it on

> [!IMPORTANT]
> Audio import needs an S3-compatible object store that you run yourself, such as MinIO. The MELOPHOS stack does not include one yet. We will add one once a transcription model is installed, because until then it would sit unused.

Audio import is off until both settings below are set. The upload route answers 503 until then. Turning it off again fails any recording still waiting with a message asking for it to be uploaded again. The tidy-up then removes it.

| Setting | Meaning |
| --- | --- |
| `S3_ENDPOINT`, `S3_BUCKET`, `S3_ACCESS_KEY`, `S3_SECRET_KEY`, `S3_REGION` | Your S3-compatible store. The server signs its own requests, so no extra package is needed. The bucket must exist and the access key needs to put, read, delete and list objects in it |
| `AUDIO_TRANSCRIBER` | The name of the model the worker runs |

The compose file passes these settings to the server and the worker. Give the bucket an expiry rule on the `audio/` prefix (a day is plenty) as a backstop to the tidy-up below.

### Recordings left behind

A recording can outlive its song: its account is deleted while it waits in the queue, a delete fails while storage is down or an upload fails after the recording was stored. None of these loses track of it:

- Deleting a song (or an account with its songs) writes the recording's key to the `object_deletions` table in the same transaction, through a database trigger (migration 016).
- The upload route writes the key there before it stores the recording, due an hour later. It takes the key out once the song exists. An upload that fails after storing tries to delete the recording at once and, if that fails too, leaves the key due straight away.
- Every hour the worker's tidy-up deletes up to 100 recordings waiting there, those tried least recently first, for at most two minutes. A delete that fails stays for the next run.

As a second line, the tidy-up also lists what is stored under `audio/` and deletes any recording that no song points at. It looks at up to 10 000 recordings a run and only at keys in the exact form the server writes (`audio/<account>/<song>`). A recording younger than an hour is left alone, because the upload route stores it a moment before it makes the song. If the store cannot be reached, the rest of the tidy-up still runs. The worker also removes copies of recordings left in its temp folder by a worker that was killed mid-transcription, each time it starts.

### The transcriber

No transcription model is installed. Basic Pitch and Transkun are the candidates. Neither has been shown to install and run on the server image's Python 3.14 on arm64. The worker has a seam for one: a class with a `transcribe(path, progress)` method that returns notes, registered in `TRANSCRIBERS` in `server/worker/jobs.py` under the name `AUDIO_TRANSCRIBER` selects. A name that is not registered stops both processes at start, so the upload route never opens for a model the worker cannot run. A registered model that fails to load leaves the worker running and fails each queued recording with "audio transcription is not installed on this server" instead of waiting for ever. A model that reports progress is stopped at its next report once its song is deleted.

The tests drive the whole path with a fake model that returns known notes. Accuracy on real piano recordings has not been measured, because there is no model to measure.

## Video (prototype)

`server/worker/video.py` reads a falling-note tutorial video. It needs the optional `video` extra (`pip install -e ".[video]"` in `server/`), which adds OpenCV and NumPy. The extra is not in the server image or its lock file and nothing in the server calls the prototype yet. It has a hashed lock of its own, `server/requirements-video.lock`.

1. The keyboard strip is found in the median of up to 31 frames spread across the video. Its rows are the longest run of rows in which more than 35% of the pixels look like white keys: brightness over 170 and saturation under 60, both out of 255.
2. White keys are the bright runs along a line near the bottom of the strip and black keys the dark runs near the top. 52 white keys is an 88-key keyboard from A0. Any other count up to 52 is taken to start on a C near middle C. More than 52 white keys is refused, as is a count that would put keys outside A0 to C8.
3. A key is lit when the patch read on it is strongly coloured. The hues of every lit patch are split into two groups and the group with the lower notes is the left hand.
4. A note is a run of frames in which a key stays lit in the same colour. It starts at its first lit frame and ends at the first frame in which the key is not lit.

`read_video` decodes the video twice. The first pass counts the frames and keeps up to 31 of them for step 1. The second reads the keys of every frame. It refuses a video rather than cut it short when it has more frames than its `max_frames` limit, frames larger than `max_pixels` (1920 by 1080 by default) or more than two hours of frames. The notes are held to the same limit as an uploaded MIDI file: more than 50 000 is refused. The picture size is checked on what OpenCV reports and again on the first decoded frame, because a file's header can claim a smaller picture than its frames decode to.

### Known limits

Each of these gives a wrong keyboard or wrong notes:

- a key held for about half the sampled frames or more, because the median frame then shows it lit
- a keyboard tilted by more than about 0.75 degrees: at 1.0 degree an 88-key layout lost its end keys and none of the 80 notes in the test piece matched
- pastel hand colours, with a saturation under 90 out of 255
- black keys lit at under about 40% of their full brightness: at 35% only 8 of the 19 black-key notes in the test piece were read
- a key played again in the same colour with no unlit frame in between, which reads as one long note
- hand colours within 25 degrees of hue of each other, which are read as one hand
- 76-key and cropped keyboards, which the rule that a keyboard starts on a C places wrongly
- frame rates under 20 frames a second, where one frame lasts longer than the 50 ms tolerance: at 15 a second a fifth of the note ends in the test piece fell outside it
- a striped pattern of 7 to 50 stripes or exactly 52, which is taken for white keys

### Before a route uses it

OpenCV decodes the video inside the process that calls `read_video`. That process holds up to 31 full frames at once on top of what the decoder needs, so a small file at a high resolution takes a lot of memory. On a two-second clip at 30 frames a second, the peak memory footprint of the whole Python process was 345 MiB at 1080p (a 0.56 MB file) and 1 275 MiB at 4K (a 1.7 MB file), measured on macOS. Importing OpenCV and NumPy alone takes 22.2 MiB. `read_video` now refuses 4K with its default `max_pixels`. A route that accepts video must:

- read the file size, duration, resolution and frame count from the container and check each against a limit before decoding anything
- accept only the container formats it expects and have the decoder enforce them too. FFmpeg picks the format from the content, not the name: in our tests a 40-byte concat script named `.mp4` decoded another MP4 next to it and an `.m3u8` playlist read a file from another folder by its absolute path. `read_video` sets `OPENCV_FFMPEG_CAPTURE_OPTIONS` to allow only local files in the MP4 family, which refuses both
- run the decoder in a separate process with limits on memory, CPU and time, no network access, an empty environment (no database or storage credentials) and only the one uploaded file visible. Blocking the network is not enough on its own, because the notes go back to the uploader
- install OpenCV and NumPy from `server/requirements-video.lock`, which pins them with hashes. FFmpeg comes inside the OpenCV wheel, so the lock is compiled again from `requirements-video.in` whenever OpenCV or FFmpeg release a security fix

### Accuracy on synthetic videos

`accuracy()` matches each note of a known MIDI file to at most one detected note of the same pitch that starts within the onset tolerance, pairing as many notes as can be paired. It reports precision, recall, hand accuracy and end accuracy. An end counts as right when it is within the end tolerance of the written end. Both tolerances are 50 ms.

`server/tests/test_video_import.py` draws videos from a MIDI file and reads them back. The piece is a right-hand melody over a left-hand bass for 32 beats, then a bar with the left hand above the right and a bar with both hands in one range: 80 notes. A split at middle C gets 13 of the 16 notes in those two bars wrong, so only the colours can get them right. The videos are written as MP4 at 30 frames a second:

| Video | Precision | Recall | Hand accuracy | End accuracy | Largest onset error | Largest end error |
| --- | --- | --- | --- | --- | --- | --- |
| 88 keys, 1280 by 360 | 1.000 | 1.000 | 1.000 | 1.000 | 17 ms | 18 ms |
| 61 keys, 960 by 300, strip higher in the frame | 1.000 | 1.000 | 1.000 | 1.000 | 17 ms | 18 ms |
| 88 keys, 1280 by 360, with grain and blur | 1.000 | 1.000 | 1.000 | 1.000 | 17 ms | 18 ms |

The same piece drawn straight into memory with no codec, as the quick test does, scores 1.000 on all four with largest errors of 17 ms at the start of a note and 18 ms at its end.

These are clean renders with flat colours, no hands in front of the keys, no overlays and no camera. **Real tutorial videos are untested**, so these figures say nothing about them yet. The tests skip when the extra is not installed and CI does not install it.

## Built-in pieces

The Studio carries a few public-domain melodies so that a new install has something to practise on. A starter library on the server is planned.
