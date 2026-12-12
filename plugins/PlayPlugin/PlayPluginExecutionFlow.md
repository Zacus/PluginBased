# PlayPlugin execution flow

## Ownership and lifetime

`PlayPlugin::initialize()` creates one `PlayPluginSession` and publishes a weak reference through `PlaybackContext.session`. QML observes the session, its `PlayerEngine` and its `PlaylistModel` under C++ ownership. The context can be null during startup, shutdown or replacement. Independently constructed engines never register themselves.

```text
PlayPlugin
└── PlayPluginSession
    ├── PlaylistModel, playlistOpen, resume intent
    └── PlayerEngine
        └── PlaybackPipeline
            ├── QtRhiVideoPresenter  ── weak reference ──> current FFmpegSurface
            ├── platform audio output and tempo processor
            └── SdkPlaybackAdapter
                └── SDK PlaybackSession for the open media
```

The page owns the output item, dialog and transient input state. Destroying the page releases its scene graph. The SDK borrows the presenter and audio dependencies until the adapter has stopped the session.

## Platform audio

macOS uses CoreAudio. Windows and Linux use `QtAudioOutput` with the default `QAudioSink` device. Windows hands Float32 to Qt for conversion to the endpoint mix format. Linux uses Float32 or converted Int16 at the supplied sample rate and channel count. Each new sink queries the current default device. Video-only playback skips audio device initialization and audio drain. Media with an audio track requires a compatible device.

The Qt worker owns the sink on a dedicated thread. A producer lends one PCM buffer until the worker has written it or cancelled the request. Pause preserves queued audio. A seek flush cancels any pending write, advances the generation and discards the old sink. A concurrent seek waits for fallback device operations before accepting new audio. The audio clock advances by played frames scaled to media time. Video-only playback freezes its clock at EOF. Device failure during playback or drain is reported as an error so the session cannot signal successful EOF for discarded audio.

## Navigation

1. The host pushes `PluginPage`. It calls the loaded item's optional `setHostActive(true)` after loading and the transition have finished, provided the page is still current.
2. `PlayerView` needs a live session, completed component, active page and a window for its surface. It binds that surface and enables input only while its binding matches. Creating a page never writes the current playlist index.
3. On deactivation the page revokes input and releases its own binding. Destruction of the current output also suspends playback. A stale release from an old page cannot detach a newer output.
4. Leaving during playback records a single resume request and pauses. A successful rebind submits the newest compatible frame, then consumes the request if the same media is still paused and unfinished. A manual pause stays paused. Audio-only playback follows the same rule without waiting for a frame.
5. Opening another file, stopping, a fatal error, drained EOF and shutdown cancel the request. Navigation alone never calls SDK open, stop or seek. No state is saved across process restarts.

## Commands and event ordering

- The session connects playlist selection to `PlayerEngine::open` once. The engine resets the old media before submitting a request. Synchronous errors leave it stopped. A newer open, stop, error or close invalidates an older operation even inside a direct signal handler.
- `PlaybackPipeline` creates the adapter lazily and supplies retained audio controls and playback rate. `SdkPlaybackAdapter::tryOpenFile` creates one SDK session per accepted open. Playing means the SDK accepted the request. Media info arrives asynchronously.
- SDK callbacks travel through a per-open event bridge. Queued position, completion and EOF signals also carry the command identity captured before posting. The SDK router checks request identity, requested position and acceptance epoch. A different actual landing position is valid.
- Repeated skips accumulate from the last requested position. Rate changes wait for media info and the latest seek. A pending rate change blocks seeking until confirmation or rollback. The plugin continues to process confirmations while detached. A synchronous rate rejection keeps the previous rate and media.
- The runtime drains accepted audio and video before reporting EOF. The adapter checks identity between the three completion signals. The engine retains the final frame in Paused and allows an explicit seek. Stop and fatal errors clear the frame, media, position and duration.

## File input and paused seeking

Some local MOV/MP4 files contain more consecutive video packets than the runtime can queue before seeing audio. The single decoder can otherwise stall waiting for an audio clock that has no samples. For seekable local MOV-family inputs with both tracks, the demuxer compares decode timestamps across streams and preserves each stream's order. It buffers at most 128 compressed packets and 8 MiB plus the current input packet. A successful seek clears the old lookahead. Audio-only, video-only and streaming inputs bypass this path.

If pause arrives after a seek or rate change started, the decoder finishes the pending seek boundary without resuming playback. A seek started while paused prefers a video preview. If a device flush fails while the timeline changes, the session rejects the seek and stops the invalid timeline.

## Frames and native fallback

Worker threads convert frames into shared storage and replace the presenter's latest frame. At most one queued GUI wake is outstanding. It captures no frame or page. The GUI thread reads the current target and latest content, then submits outside the lock. A detached preview can still replace the cache. Binding and frame versions prevent double delivery after a synchronous replay.

`FFmpegSurface` carries binding and content IDs into the scene graph. A late texture failure has to match both to affect the current media. Missing output during navigation leaves native rendering enabled for a compatible return. A real failure or an incompatible cached native frame can trigger one CPU fallback per media. The SDK can recreate the decoder and seek during that recovery. An explicit pause during recovery takes precedence over automatic audio resumption. A device resume failure is reported to the engine.

## Shutdown and checks

The plugin blocks new commands and clears resume intent, unpublishes the session while its objects are still alive, then stops the SDK. It invalidates callbacks and joins workers before destroying the bridge, adapter and borrowed dependencies. Shutdown is idempotent and needs no final GUI wake.

Run the navigation and playback checks from the repository root with a configured Debug build.

```sh
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error \
  -R '^(plugin_page_lifecycle|playplugin_(navigation|session|playback|presenter|sdk_playback_adapter))$'
```

`playplugin_navigation` loads the production module and QML. The engine and session tests use a recording SDK factory to check exact commands. Presenter tests exercise worker submission, cancellation and rebind. SDK diagnostics remain available in `PlayPerf: sdk` logs.
