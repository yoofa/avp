## Audio & Video Player Project
inspired by Android NuPlayer

also use some project from Chromium to simplify cross-playform issues in the future

tools:
```
use chromium_tools.py from vsyf/chromium_tools to install chromium tools
```

Download:
```
gclient config --unmanaged git@github.com:vsyf/avp.git --name src
gclient sync -j16
```

build:
```
gn gen out/Default --export-compile-commands
ninja -C out/Default
```

### Playback integration tests

Run the commands from the workspace root. The runner rebuilds the test targets,
generates local fixtures with FFmpeg (`libx264` and AAC), and exits nonzero on
failure. The generated media and the Android fixture in the app cache are
temporary.

If the build directories do not exist yet, generate the ones you need.

```sh
gn gen out/Default
gn gen out/Debug_arm64 --args='target_os="android" target_cpu="arm64"'
```

```sh
python3 avp/test/run_player_integration.py host
python3 avp/test/run_player_integration.py android --mode pcm
python3 avp/test/run_player_integration.py android --mode offload
```

The host command uses the existing Linux GN output directory (`out/Default` by
default). It exercises the native player through EOF, restart, pause, stop,
reset, and video track selection. The MP4 and Matroska seek tests use H.264 with
a keyframe every two seconds. They check the first rendered PTS after a
previous-sync seek to 2700 ms, then check that the frames advance after resume.
A burst of 32 alternating seeks followed by a seek to 4700 ms must render
from the 4000 ms GOP.

The Android command needs `adb`, `autoninja`, a connected API 29+ device, and an Android GN
output directory (`out/Debug_arm64` by default). It installs or updates the
debug `AvpDemo` and the separate `AvpPlaybackTest` APK. The test uses the public
SDK with a MediaCodec output surface and the platform AudioTrack. It submits
160 seeks during playback, pauses, and seeks to 4600 ms using closest-sync.
It checks for a seek completion callback, a video sample, and a paused
position of 4000 ms, then checks that the video and clock advance after resume.
Intermediate requests can be coalesced, so the callback count is printed for
diagnostics. Offload mode requires an audio route that supports AAC-LC offload
and fails if the Android AudioTrack log shows PCM fallback.

Use `--out` with either command to select a different build directory. On
Android, use `--serial` to select a device or `--seeks 12` for a short smoke
test. Use the unit suites to complement the end-to-end checks.

```sh
ninja -C out/Default player_unittests aac_offload_unittests
./out/Default/player_unittests
./out/Default/aac_offload_unittests
```

## Subtitles

See [subtitle formats, SDK examples and tests](docs/subtitles.md).
