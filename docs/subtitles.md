# AVP subtitles

During prepare, the player picks a supported embedded subtitle using the
following order:

1. Preferred subtitle languages in the order supplied to the builder.
   Within a language preference, an exact tag wins over a primary-language
   match. At the same match level, full subtitles precede forced tracks and
   the container's default flag breaks ties between otherwise equal tracks.
2. A forced track matching the selected audio track's language.
3. A track marked default, then the first supported track.

The Android Demo supplies the system locale order, including ISO 639-3
alternatives for container language tags. Manual selection and **Off** apply
through playback and seek. **Add subtitle** opens the Android system picker
and selects a ready imported track.

## Implemented so far

- Embedded SubRip and external SRT play through the same subtitle
  timeline, with track switching, delay, overlapping cues, and seek support.
- External Blu-ray PGS (.sup) and Matroska PGS use a native decoder with palette
  transparency, multiple rectangles, and explicit clear events.
- The Android SDK and demo render text and bitmap cues above the video
  SurfaceView. Subtitle selection uses the shared playback clock and can
  update the overlay while paused.
- Matroska ASS/SSA, PGS, WebVTT, SubRip, and VobSub tracks play through the
  subtitle output. ASS/SSA uses libass to render styled and animated text and
  Matroska font attachments.

Select a subtitle by its published track ID. Embedded subtitles and external files
appear in the same track list. Adding a source reserves an ID and starts loading
on a worker. The source appears in the list once ready. It starts deselected.
A negative return value means submission failed. Later failures go to the
subtitle listener and leave playback running.

## C++

After setting the media source and registering a player listener:

```cpp
player->SetSubtitleOutput(output);  // shared_ptr<ave::player::SubtitleOutput>
int32_t id = player->AddSubtitleSource("/movies/English.srt");
```

In the track-change listener, enumerate the current snapshot. Use the returned
ID for selection or removal. Enumeration indices can change after removal.

```cpp
for (size_t i = 0; i < player->GetTrackCount(); ++i) {
  int32_t track_id = -1;
  bool selected = false;
  if (player->GetTrackInfo(i, &selected, &track_id) && track_id == id &&
      !selected) {
    player->SelectTrack(track_id, true);
    break;
  }
}
```

An output implements `OnCues(std::shared_ptr<const SubtitleCueGroup>)`. Each
snapshot replaces the complete display, including an empty group to clear it.
Native callbacks run on the player looper. Submit subtitle selection directly
from a callback or dispatch onto the application thread. Keep rendering work off
the looper. Use `SetSubtitleDelay(250000)` to show subtitles 250 ms later,
`SelectTrack(id, false)` to turn them off, and `RemoveSubtitleSource(id)`
to remove an external track or cancel a pending add.

## Android

Place a match-parent `io.github.yoofa.avp.SubtitleView` above the SurfaceView
and below playback controls. Supply the actual displayed surface bounds in
overlay-local pixels after layout, including while paused.

```java
player.setSubtitleOutput(subtitleView);
player.setSubtitleViewport(width, height, left, top, right, bottom);
int requestId = player.addSubtitleSource("/storage/emulated/0/Movies/English.srt");
```

Register a listener before adding sources. In
`SubtitleTrackListener.onTracksChanged()`, enumerate `getTrackInfo(i)`. When
the user chooses a row, call `trySelectTrack(info.getTrackIndex(), true)`.
`getTrackIndex()` carries the stable native ID. `onSubtitleError(id, status)`
identifies a failed request. UI callbacks run on the main thread.
For a content provider, open a seekable asset and pass its length and offset
through the descriptor overload:

```java
try (AssetFileDescriptor asset = resolver.openAssetFileDescriptor(uri, "r")) {
    if (asset != null) player.addSubtitleSource("English.srt", asset);
}
```

## Source and lifecycle behavior

| Input | Support |
| --- | --- |
| External SRT | UTF-8 and BOM-marked UTF-16, CRLF/LF, multiline and overlapping cues. Full timing index supports forward and backward seeks. |
| Embedded SubRip | Matroska UTF-8 blocks and timestamped SubRip packets from the FFmpeg demuxer. Selecting an embedded track drains packets already queued by the demuxer. Unselected tracks retain up to 256 recent packets each. Previously delivered cues remain in the player timeline. Matroska can also recover unseen spanning blocks when CueDuration and CueRelativePosition are present. Other inputs can miss an unseen cue which began before the seek point. |
| External and Matroska ASS/SSA | libass rendering with Matroska font attachments, positioning, karaoke, transforms, fades, vector drawings, and composited layers. The player rerenders active animations against the media clock. |
| Matroska and external VobSub | Native DVD subpicture decoding with RGB palettes, transparency, interlaced RLE, and SPU clear times. For local paths, either file can be supplied and the player looks for the same-stem companion. Android's system picker accepts both documents. The external reader selects the IDX default language stream. |
| External TTML/IMSC1 and MP4 `stpp` | UTF-8 timed paragraphs, line breaks, overlapping cues, and percentage-based regions with vertical placement. MP4 cues are clipped to each sample's presentation interval. Supports TTML media time, including clock expressions with frames and subframes and h/m/s/ms/f/t offsets. Dynamic span timing, style rendering, SMPTE timecodes and wall-clock timing remain pending. |
| MP4 `tx3g` and `wvtt` | Plain cue text using sample timestamps and durations. MP4 `tx3g` supports UTF-8 and BOM-marked UTF-16. Boxed WebVTT carries multiple cues and supports percentage-based cue placement and sizing. The indexed subtitle track can seek independently from audio and video. Text styles and tx3g placement remain pending. |
| External and Matroska/WebM WebVTT | Plain cue text, timing, and overlapping cues. External WebVTT supports percentage-based `line`, `position`, and `size`, with cue box anchors. Regions, line-number placement, vertical text, inline style, and timed spans remain pending. |
| HLS subtitle renditions | The selected variant exposes its `EXT-X-MEDIA:TYPE=SUBTITLES` tracks. WebVTT supports `X-TIMESTAMP-MAP`, MPEGTS rollover, and an optional shared header. CMAF/fMP4 `stpp` supports IMSC1 text. The subtitle worker reads only the selected rendition and replaces its packet queue on switch or VOD seek. Live windows can align by `EXT-X-PROGRAM-DATE-TIME` when both playlists provide it. |
| CEA closed captions | HLS exposes declared CEA-608 channels and CEA-708 services from H.264 and HEVC in TS and fMP4. HLS also discovers in-band services from a direct media playlist or a variant without a caption group. A variant marked `CLOSED-CAPTIONS=NONE` disables discovery. Standalone TS publishes in-band services as the stream is read, including services first seen after preparation. The decoder supports 608 text and screen commands, 708 positioned windows, basic pen styles and delay/cancel commands. HLS VOD seek can replay captions from the preceding segment before presenting the new position. |
| DVB and Teletext | MPEG-TS uses PMT descriptors to publish DVB bitmap tracks and Teletext subtitle pages. DVB supports palette-based regions and interlaced pixel objects. Teletext decodes the selected page, including page 888, into text cues. |
| AVI XSUB and MPEG-PS DVD SPU | Classic AVI with a legacy index, MPEG-4 Part 2 video, MP3 audio and DXSB/DXSA uses the internal demuxer. MPEG-PS reassembles DVD subpictures and frames MPEG-2 video and AC-3. A standalone VOB uses a fallback palette when disc palette metadata is unavailable. These paths can play without FFmpeg on Android devices that provide the required audio and video codecs. |
| Blu-ray PGS (.sup and Matroska) | Native C++ decoding with or without FFmpeg. Assembles display sets from packets and supports palette alpha, multiple rectangles, source-object cropping and clear events. Matroska seek recovery uses cue positions and replays up to 64 preceding packets per track. Files without suitable cues may recover only at the next self-contained display set. |
| External transport | Local paths, file://, bounded seekable DataSource, HTTP(S) with a configured HTTP provider and known content length. Android content:// uses the descriptor overload. |

The player keeps embedded track indices and gives external tracks separate IDs.
AVPSubtitleDecoder runs on the existing player looper. It reads the selected
embedded track from ContentSource and loads external tracks on its worker.
The decoder owns track selection, the subtitle timeline, scheduling and
SubtitleOutput. The player supplies playback state and the shared clock. Subtitle timing
reads the same AVSyncController playback position used by the player. A wakeup
rechecks that position. Pause and buffering suspend scheduled advances. Seek,
rate, delay, and viewport changes cause reevaluation. Changing subtitles affects
only subtitle state. Stop clears the presentation and retains ready external
tracks for the next prepare. Reset/release invalidate pending work and discard
the tracks.

External file loading is bounded (64 MiB per file, 96 MiB in admitted file sizes
per session). Text parsing has a smaller limit. The PGS backend retains compressed
input and decodes display sets on demand. Supplied video/viewport coordinates
and ordered bitmap cues also carry the libass output.

## Styles and remaining limits

Android renders text spans for bold, italic, underline, foreground and
background colors. SRT and WebVTT handle inline tags, tx3g handles per-sample
`styl` runs, and TTML accepts basic inherited and referenced styles.
WebVTT author CSS, complete TTML styling and timed spans remain pending.

Matroska PGS uses subtitle cues where available and otherwise scans up to
16 MiB from a preceding cluster in the 30-second preroll window. HLS CEA
preroll reads at most one preceding segment. Very long-lived caption state
can require an earlier acquisition point. Standalone MPEG-TS and MPEG-PS
still use sequential reads and have no indexed seek.

The legacy readers cover the tested AVI and VOB profiles. OpenDML AVI,
complex DVB graphics and full Teletext national character and layout options
remain outside that coverage. HLS broadcast subtitle verification still
needs long-running production streams, and DASH needs a content source and
subtitle AdaptationSet support.

Use the original `media-test-asserts/subtitle_tests` samples to verify track
discovery, actual rendering, forward and backward seeks, and clearing. For
timing checks, compare the displayed cue against the timestamp burned into
the video.

## Verification

From the workspace root:

```sh
autoninja -C out/Default_Release
out/Default_Release/media_unittests
out/Default_Release/player_unittests
python3 avp/test/run_player_integration.py host --out out/Default_Release
# Optionally verify original bitmap and HLS subtitle samples.
python3 avp/test/run_player_integration.py host --out out/Default_Release \
  --subtitle-fixtures ../media-test-asserts/subtitle_tests
autoninja -C out/Android_Release_arm64
python3 avp/test/run_player_integration.py android --out out/Debug_arm64 --mode overlay
python3 avp/test/run_player_integration.py android --out out/Debug_arm64 --mode overlay-bitmap
```

The host integration suite tests UTF-8 SRT, UTF-16 SRT and TTML from a local HTTP server. It adds and selects each track while paused, seeks forward and backward, then verifies that removing the track clears the caption.

With the optional fixtures, the host suite also checks HLS WebVTT and IMSC1
default selection, paused WebVTT track switching, turning subtitles off,
seeking in both directions, and preparing again after stop. A live WebVTT case
checks a shared header, timestamp rollover, and alignment across different
playlist sequence numbers and time zones. A rolling-window case exercises
playlist refresh without a program-date-time anchor.

The host suite also checks default selection of CC1, paused switching to
SERVICE1, caption erasure, and seek in both directions. The original
`hls/closed_caption` fixture contains only one AAC access unit per segment
and reverses the DTVCC start and data flags. Test copies stream-copy the video
into video-only TS, and the 708 copy corrects the reversed flags.

The Linux suite also exercises standalone TS with DVB subtitles, Teletext
888 and CEA-608/708, native AVI and MPEG-PS bitmap packet decoding, and
Matroska PGS seek after removing subtitle cue offsets. On the Android 12
tablet, the arm64 Release APK displayed AVI XSUB, VOB DVD SPU and DVB bitmaps
and Teletext 888 from the original samples. The tablet also displayed
CC1 from an HEVC/fMP4 HLS rendition and rendered bold, italic and red SRT text.

The Android overlay tests check automatic language selection and read composed
SurfaceView pixels before and after deselection and reselection while paused.
`overlay` uses text and `overlay-bitmap` uses an ASS drawing. Both use a
private virtual display.
On an Android 12 tablet, the sample suite also verified embedded English and
Chinese SubRip switching while paused and following seeks, external English
and UTF-8 BOM Chinese SRT, overlapping cues, and external PGS rendering,
clearing, and restoration after a seek. SRT markup currently remains literal.
All four Matroska samples reported their expected subtitle tracks. The
Android arm64 Release build with `enable_ffmpeg=false` also passed overlay
checks for the original `mkv/pgs.mkv` and `external/pgs/sample.sup` fixtures,
including seek and a clear interval. Basic embedded and external WebVTT
passed the same tablet playback checks. The MP4 `mov_text_multi.mp4` and
`webvtt.mp4` fixtures passed subtitle overlay, seek recovery, and clearing
checks. The tx3g fixture also passed English/Chinese switching while paused.
The original `ttml.mp4`, `basic_ttml1.ttml` and `imsc1_text.ttml` passed on
the same tablet, including seek recovery for stpp and two simultaneous
regions in the IMSC1 sample.
An Android 12 tablet also displayed both the CC1 and SERVICE1 overlays from
the HLS test copies using the Android arm64 Release APK.
Secure surfaces, tunneled video and vendor HDR hardware planes require separate
device validation.
