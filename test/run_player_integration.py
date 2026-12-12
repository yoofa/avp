#!/usr/bin/env python3
"""Generate local fixtures and run AVP playback integration tests."""

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
from threading import Thread


WORKSPACE = Path(__file__).resolve().parents[2]
APP = "io.github.yoofa.avpdemo"
INSTRUMENTATION = f"{APP}.playbacktest/.PlaybackTest"


def fix_reversed_dtvcc(data):
    signature = b"\xb5\x00\x31GA94\x03"
    data = bytearray(data)
    pos = data.find(signature)
    starts = continuations = 0
    # The fixture stores DTVCC start and data flags the wrong way around.
    # Its complete DTVCC triplets fit in one TS packet.
    while pos >= 0:
        flags = pos + len(signature)
        if data[flags] & 0x40:
            for k in range(data[flags] & 31):
                header = flags + 2 + 3 * k
                if header // 188 != flags // 188:
                    break
                if data[header] == 0xfe:
                    starts += 1
                    data[header] = 0xff
                elif data[header] == 0xff:
                    continuations += 1
                    data[header] = 0xfe
        pos = data.find(signature, flags)
    return data, starts, continuations


def prepare_cea_fixture(source, target, repair_dtvcc):
    """Keep the original video and captions while dropping the truncated audio."""
    target.mkdir()
    for playlist in source.glob("*.m3u8"):
        text = playlist.read_text(encoding="utf-8")
        (target / playlist.name).write_text(
            text.replace("#EXT-X-VERSION:4", "#EXT-X-VERSION:7")
                .replace(",mp4a.40.2", ""),
            encoding="utf-8",
        )
    for segment in source.glob("*.ts"):
        if not repair_dtvcc:
            ffmpeg("-i", segment, "-map", "0:v:0", "-c", "copy", target / segment.name)
            continue
        data, starts, continuations = fix_reversed_dtvcc(segment.read_bytes())
        if starts != 6 or continuations != 37:
            raise ValueError(f"{segment}: unexpected DTVCC fixture layout")
        with tempfile.NamedTemporaryFile(suffix=".ts") as corrected:
            corrected.write(data)
            corrected.flush()
            ffmpeg("-i", corrected.name, "-map", "0:v:0", "-c", "copy",
                   target / segment.name)


def carry_cea_across_segments(source, target):
    """Leave CC1 visible at the end of segment 0 and remove it from segment 1."""
    target.mkdir()
    signature = b"\xb5\x00\x31GA94\x03"
    for path in source.iterdir():
        output = target / path.name
        if path.name not in ("seg_000.ts", "seg_001.ts"):
            output.symlink_to(path)
            continue
        data = bytearray(path.read_bytes())
        pos = data.find(signature)
        changes = 0
        while pos >= 0:
            flags = pos + len(signature)
            if (flags + 4) // 188 == flags // 188 and data[flags] & 31:
                header, first, second = data[flags + 2:flags + 5]
                if header == 0xfc and (first, second) != (0x80, 0x80):
                    if path.name == "seg_001.ts" or (first, second) == (0x94, 0x2c):
                        data[flags + 3:flags + 5] = b"\x80\x80"
                        changes += 1
            pos = data.find(signature, flags)
        if changes == 0:
            raise ValueError(f"{path}: no CC1 changes for the preroll fixture")
        output.write_bytes(data)


def fragment_cea_fixture(source, target):
    target.mkdir()
    segments = target / "segments.txt"
    segments.write_text(
        "".join(f"file '{path}'\n" for path in sorted(source.glob("seg_*.ts"))),
        encoding="utf-8",
    )
    ffmpeg("-f", "concat", "-safe", "0", "-i", segments, "-map", "0:v:0",
           "-c", "copy", "-f", "hls", "-hls_time", "6", "-hls_playlist_type",
           "vod", "-hls_segment_type", "fmp4", target / "video.m3u8")
    (target / "master.m3u8").write_bytes((source / "master.m3u8").read_bytes())


def remove_matroska_cue_offsets(source, target):
    """Replace CueRelativePosition elements with same-size EBML Void elements."""
    data = bytearray(source.read_bytes())

    def elements(start, end):
        while start < end:
            offset = start
            first = data[start]
            if not first:
                raise ValueError("Invalid EBML element ID")
            id_width = 9 - first.bit_length()
            kind = int.from_bytes(data[start:start + id_width], "big")
            start += id_width
            first = data[start]
            if not first:
                raise ValueError("Invalid EBML element length")
            size_width = 9 - first.bit_length()
            length_mask = (1 << (size_width * 7)) - 1
            size = int.from_bytes(data[start:start + size_width], "big") & length_mask
            start += size_width
            limit = end if size == length_mask else start + size
            if limit > end:
                raise ValueError("EBML element extends outside its parent")
            yield kind, offset, start, limit
            start = limit

    def visit(start, end):
        for kind, offset, payload, limit in elements(start, end):
            if kind in (0x18538067, 0x1C53BB6B, 0xBB, 0xB7):
                visit(payload, limit)
            elif kind == 0xF0:
                data[offset] = 0xEC

    visit(0, len(data))
    target.write_bytes(data)


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def ffmpeg(*args):
    run("ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", *args,
        timeout=60)


def make_video(path, seconds, audio=False):
    inputs = ["-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25"]
    audio_options = []
    if audio:
        inputs += ["-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100"]
        audio_options = ["-c:a", "aac", "-ac", "2"]
    ffmpeg(*inputs, "-t", str(seconds), "-c:v", "libx264", "-threads:v", "1",
           "-pix_fmt", "yuv420p", "-g", "50", "-sc_threshold", "0", "-bf", "0",
           *audio_options, "-movflags", "+faststart", path)


def run_host(args, fixtures):
    run("ninja", "-C", args.out, "player_integration_unittests")
    binary = args.out / "player_integration_unittests"
    single = fixtures / "single.mp4"
    multi = fixtures / "multi.mp4"
    seek_mp4 = fixtures / "seek.mp4"
    seek_fragmented = fixtures / "seek-fragmented.mp4"
    seek_mkv = fixtures / "seek.mkv"
    subtitles = fixtures / "captions.srt"
    subtitles.write_text("1\n00:00:00,000 --> 00:00:01,000\nEmbedded caption\n\n2\n00:00:03,000 --> 00:00:07,500\nLater caption\n", encoding="utf-8")
    (fixtures / "captions-utf16.srt").write_text(
        subtitles.read_text(encoding="utf-8"), encoding="utf-16"
    )
    (fixtures / "captions.ttml").write_text(
        '<tt xmlns="http://www.w3.org/ns/ttml" xmlns:ttp="http://www.w3.org/ns/ttml#parameter"'
        ' ttp:frameRate="25" ttp:tickRate="1000"><body><div>'
        '<p begin="0f" end="1000t">Embedded caption</p>'
        '<p begin="00:00:03:00" dur="4500t">Later caption</p>'
        '</div></body></tt>', encoding="utf-8")
    make_video(single, 2)
    make_video(seek_mp4, 8)
    ffmpeg("-i", single, "-map", "0:v", "-map", "0:v", "-c:v:0", "copy",
           "-filter:v:1", "scale=480:270", "-c:v:1", "libx264",
           "-threads:v:1", "1", "-metadata:s:v:0", "language=eng",
           "-metadata:s:v:1", "handler_name=Alternate camera", multi)
    ffmpeg("-i", seek_mp4, "-c", "copy", seek_mkv)
    surround_mkv = fixtures / "surround.mkv"
    ffmpeg("-i", single, "-f", "lavfi", "-i", "sine=sample_rate=48000",
           "-map", "0:v", "-map", "1:a", "-map", "1:a", "-map", "1:a",
           "-map", "1:a", "-t", "1", "-c:v", "copy", "-c:a:0", "truehd",
           "-c:a:1", "ac3", "-c:a:2", "dca", "-c:a:3", "eac3",
           "-strict", "experimental", surround_mkv)
    ffmpeg("-i", seek_mp4, "-c", "copy", "-movflags",
           "+empty_moov+frag_keyframe+default_base_moof", seek_fragmented)
    subtitled = fixtures / "captions.mkv"
    alternate = fixtures / "alternate.srt"
    alternate.write_text("1\n00:00:00,000 --> 00:00:07,500\nAlternate caption\n", encoding="utf-8")
    ffmpeg("-i", seek_mp4, "-i", subtitles, "-i", alternate, "-map", "0:v",
           "-map", "1:s", "-map", "2:s", "-c", "copy", "-cluster_time_limit", "1000", subtitled)
    tx3g = fixtures / "captions.mp4"
    ffmpeg("-i", seek_mp4, "-i", subtitles, "-i", alternate, "-map", "0:v",
           "-map", "1:s", "-map", "2:s", "-c:v", "copy", "-c:s", "mov_text", tx3g)
    for playlist, segment_format in (("fmp4", "fmp4"), ("ts", "mpegts")):
        ffmpeg("-i", seek_mp4, "-c", "copy", "-f", "hls", "-hls_time", "2",
               "-hls_playlist_type", "vod", "-hls_segment_type", segment_format,
               "-hls_flags", "single_file", fixtures / f"{playlist}.m3u8")

    env = os.environ.copy()
    env.update(AVP_TEST_SUBTITLED=str(subtitled), AVP_TEST_TX3G=str(tx3g), AVP_TEST_VIDEO=str(single), AVP_TEST_MULTI_VIDEO=str(multi),
               AVP_TEST_SEEK_VIDEO=str(seek_mp4), AVP_TEST_TRACK_METADATA=str(multi))
    env["AVP_TEST_MKV_SURROUND_AUDIO"] = str(surround_mkv)
    print("\n=== MP4 playback ===", flush=True)
    run(binary, env=env, timeout=120)
    for audio in (False, True):
        policy_file = fixtures / ("subtitle-policy-audio.mkv" if audio else "subtitle-policy.mkv")
        audio_input = ("-f", "lavfi", "-i", "sine=frequency=440:duration=2") if audio else ()
        audio_map = ("-map", "2:a", "-c:a", "aac", "-metadata:s:a:0", "language=eng") if audio else ()
        ffmpeg("-i", single, "-i", subtitles, *audio_input, "-map", "0:v", *audio_map,
               "-map", "1:s", "-map", "1:s", "-map", "1:s", "-c:v", "copy", "-c:s", "copy",
               "-metadata:s:s:0", "language=eng", "-metadata:s:s:0", "title=preferred",
               "-metadata:s:s:1", "language=zho", "-metadata:s:s:1", "title=default",
               "-metadata:s:s:2", "language=eng", "-metadata:s:s:2", "title=forced",
               "-disposition:s:0", "0", "-disposition:s:1", "default",
               "-disposition:s:2", "forced", policy_file)
        for policy in (("forced",) if audio else ("default", "preferred")):
            case = env.copy()
            case["AVP_TEST_SUBTITLE_POLICY_VIDEO"] = str(policy_file)
            case["AVP_TEST_SUBTITLE_POLICY_MODE"] = policy
            run(binary, "--gtest_filter=*SelectsPreferredDefaultOrForcedSubtitle*",
                env=case, timeout=30)
    print("\n=== Matroska seek ===", flush=True)
    env["AVP_TEST_SEEK_VIDEO"] = str(seek_mkv)
    run(binary, "--gtest_filter=*SeekLands*:*RapidSeeks*", env=env, timeout=120)
    print("\n=== Fragmented MP4 seek ===", flush=True)
    env["AVP_TEST_SEEK_VIDEO"] = str(seek_fragmented)
    run(binary, "--gtest_filter=*SeekLands*:*RapidSeeks*", env=env, timeout=120)

    if args.subtitle_fixtures:
        (fixtures / "hls-subtitles").symlink_to(
            args.subtitle_fixtures.resolve() / "hls", target_is_directory=True
        )
        cea_source = args.subtitle_fixtures.resolve() / "hls" / "closed_caption"
        prepare_cea_fixture(cea_source, fixtures / "closed-caption-608", False)
        prepare_cea_fixture(cea_source, fixtures / "closed-caption-708", True)
        fragment_cea_fixture(fixtures / "closed-caption-708", fixtures / "closed-caption-708-fmp4")
        carry_cea_across_segments(fixtures / "closed-caption-608", fixtures / "closed-caption-preroll")
        live = fixtures / "webvtt-live"
        live.mkdir()
        (live / "master.m3u8").write_text(
            "#EXTM3U\n#EXT-X-VERSION:4\n"
            '#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="English",'
            'LANGUAGE="en",DEFAULT=YES,AUTOSELECT=YES,URI="subs.m3u8"\n'
            '#EXT-X-STREAM-INF:BANDWIDTH=350000,CODECS="avc1.64001f,mp4a.40.2",'
            'SUBTITLES="subs"\nvideo.m3u8\n',
            encoding="utf-8",
        )
        (live / "video.m3u8").write_text(
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n"
            "#EXT-X-MEDIA-SEQUENCE:101\n"
            "#EXT-X-PROGRAM-DATE-TIME:2026-01-01T04:00:06Z\n"
            "#EXTINF:6.000,\n../hls-subtitles/webvtt/seg_001.ts\n",
            encoding="utf-8",
        )
        (live / "subs.m3u8").write_text(
            "#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:6\n"
            "#EXT-X-MEDIA-SEQUENCE:40\n"
            "#EXT-X-PROGRAM-DATE-TIME:2026-01-01T12:00:00.000+08:00\n"
            "#EXTINF:6.000,\n#EXT-X-GAP\nmissing.vtt\n"
            '#EXT-X-MAP:URI="header.vtt"\n'
            "#EXTINF:6.000,\ncaption.vtt\n",
            encoding="utf-8",
        )
        # The map is one second before rollover. The TS fragment starts
        # about 7.48 seconds after rollover, so this cue begins around 0.8 s.
        (live / "header.vtt").write_text(
            "WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:8589844592,LOCAL:00:00:00.000\n",
            encoding="utf-8",
        )
        (live / "caption.vtt").write_text(
            "00:00:09.280 --> 00:00:13.680\nLive cue #02\n",
            encoding="utf-8",
        )
        rolling = fixtures / "webvtt-rolling"
        rolling.mkdir()
        (rolling / "master.m3u8").write_bytes((live / "master.m3u8").read_bytes())
        for name, sequence, extension, prefix in (
            ("video", 101, "ts", "seg"),
            ("subs", 40, "vtt", "en"),
        ):
            for step in (0, 1):
                segments = "".join(
                    f"#EXTINF:6.000,\n../hls-subtitles/webvtt/{prefix}_{index:03d}.{extension}\n"
                    for index in range(step, step + 1 + step)
                )
                (rolling / f"{name}-{step}.m3u8").write_text(
                    "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-TARGETDURATION:6\n"
                    f"#EXT-X-MEDIA-SEQUENCE:{sequence + step}\n{segments}",
                    encoding="utf-8",
                )

    rolling_started = None

    class FixtureHandler(SimpleHTTPRequestHandler):
        def do_GET(self):
            nonlocal rolling_started
            if self.path in ("/webvtt-rolling/video.m3u8", "/webvtt-rolling/subs.m3u8"):
                now = time.monotonic()
                if rolling_started is None:
                    rolling_started = now
                step = int(now - rolling_started >= 2.8)
                self.path = self.path.replace(".m3u8", f"-{step}.m3u8")
            super().do_GET()

    handler = partial(FixtureHandler, directory=fixtures)
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for subtitle in ("captions.srt", "captions-utf16.srt", "captions.ttml"):
                env["AVP_TEST_SUBTITLE_URL"] = (
                    f"http://127.0.0.1:{server.server_port}/{subtitle}"
                )
                run(binary, "--gtest_filter=*ExternalHttpSubtitle*", env=env, timeout=30)
            for playlist in ("fmp4", "ts"):
                print(f"\n=== HLS ({playlist}) ===", flush=True)
                env["AVP_TEST_HLS_URL"] = f"http://127.0.0.1:{server.server_port}/{playlist}.m3u8"
                run(binary, "--gtest_filter=*HlsPlaysAcrossSegments*", env=env, timeout=60)
            if args.subtitle_fixtures:
                for rendition in ("hls-subtitles/webvtt", "hls-subtitles/imsc1",
                                  "webvtt-live", "webvtt-rolling"):
                    print(f"\n=== HLS subtitles ({rendition}) ===", flush=True)
                    env["AVP_TEST_HLS_SUBTITLE_URL"] = (
                        f"http://127.0.0.1:{server.server_port}/"
                        f"{rendition}/master.m3u8"
                    )
                    run(binary, "--gtest_filter=*HlsSubtitleRendition*",
                        env=env, timeout=60)
                cea = fixtures / "closed-caption-708"
                master = (cea / "master.m3u8").read_text(encoding="utf-8")
                (cea / "none.m3u8").write_text(
                    "\n".join(line.replace('CLOSED-CAPTIONS="cc"', "CLOSED-CAPTIONS=NONE")
                              for line in master.splitlines()
                              if not line.startswith("#EXT-X-MEDIA:")) + "\n",
                    encoding="utf-8",
                )
                for path in ("closed-caption-608/master.m3u8",
                             "closed-caption-708/master.m3u8",
                             "closed-caption-708/video.m3u8",
                             "closed-caption-708/none.m3u8",
                             "closed-caption-708-fmp4/master.m3u8",
                             "closed-caption-preroll/master.m3u8"):
                    env["AVP_TEST_HLS_CAPTIONS_URL"] = (
                        f"http://127.0.0.1:{server.server_port}/{path}"
                    )
                    run(binary, "--gtest_filter=*HlsInBandCaptions*",
                        env=env, timeout=60)
        finally:
            server.shutdown()
            thread.join()

    if args.subtitle_fixtures:
        root = args.subtitle_fixtures.resolve()
        for name in ("avi/xsub.avi", "mpegps/dvd_subtitle.vob"):
            case = env | {"AVP_TEST_LEGACY_SUBTITLE": str(root / name)}
            run(binary, "--gtest_filter=*LegacySubtitleDemuxTest*", env=case, timeout=30)
        for name in ("dvb_subtitle", "dvb_teletext", "cea608", "cea708"):
            sample = root / "mpegts" / f"{name}.ts"
            if name == "cea708":
                corrected, starts, continuations = fix_reversed_dtvcc(sample.read_bytes())
                if starts == 0 or continuations == 0:
                    raise ValueError("Unexpected CEA-708 TS fixture layout")
                sample = fixtures / sample.name
                sample.write_bytes(corrected)
            case = env | {"AVP_TEST_BROADCAST_SUBTITLE": str(sample)}
            run(binary, "--gtest_filter=*BroadcastSubtitleTracksRender*", env=case, timeout=30)
        # Put captions beyond the demuxer's initial probe without a long intro.
        intro = fixtures / "intro.ts"
        clip = fixtures / "captions.ts"
        source = root / "mpegts" / "cea608.ts"
        ffmpeg("-i", source, "-t", "4", "-c", "copy", "-bsf:v",
               "filter_units=remove_types=6", intro)
        ffmpeg("-i", source, "-t", "8", "-c", "copy", clip)
        concat = fixtures / "concat.txt"
        concat.write_text("file intro.ts\nfile captions.ts\n", encoding="utf-8")
        late = fixtures / "late_cea608.ts"
        ffmpeg("-f", "concat", "-i", concat,
               "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo",
               "-map", "0:v:0", "-map", "1:a:0", "-c:v", "copy", "-c:a", "aac",
               "-shortest", "-muxrate", "6000000", late)
        case = env | {"AVP_TEST_BROADCAST_SUBTITLE": str(late)}
        run(binary, "--gtest_filter=*BroadcastSubtitleTracksRender*", env=case, timeout=30)
        unindexed = fixtures / "pgs-no-cue-positions.mkv"
        remove_matroska_cue_offsets(root / "mkv" / "pgs.mkv", unindexed)
        case = env | {
            "AVP_TEST_BITMAP_VIDEO": str(unindexed),
            "AVP_TEST_BITMAP_MODE": "pgs",
        }
        run(binary, "--gtest_filter=*LocalBitmapSubtitleFixture*", env=case, timeout=30)
        sidecar_video = fixtures / "subtitle-preview.mp4"
        ffmpeg("-i", seek_mp4, "-c:v", "libx264", "-threads:v", "1",
               "-g", "1", sidecar_video)
        examples = (
            ("mkv/ass_fonts.mkv", None, "ass"),
            ("mkv/pgs.mkv", None, "pgs"),
            ("mkv/vobsub.mkv", None, "vobsub"),
            (None, "external/ass/advanced_styles.ass", "ass"),
            (None, "external/ass/basic.ass", "basic-ass"),
            (None, "external/ssa/basic.ssa", "ssa"),
            (None, "external/vobsub/sample.idx", "vobsub"),
            (None, "external/vobsub/sample.sub", "vobsub"),
            (None, "external/vobsub/sample.idx", "vobsub-pair"),
        )
        for media, subtitle, kind in examples:
            print(f"\n=== Bitmap subtitle: {media or subtitle} ===", flush=True)
            case = env.copy()
            case["AVP_TEST_BITMAP_VIDEO"] = str(root / media if media else sidecar_video)
            if kind == "vobsub-pair":
                case["AVP_TEST_BITMAP_COMPANION"] = str(root / "external/vobsub/sample.sub")
            case["AVP_TEST_BITMAP_MODE"] = "vobsub" if kind == "vobsub-pair" else kind
            if subtitle:
                case["AVP_TEST_BITMAP_SIDECAR"] = str(root / subtitle)
            run(binary, "--gtest_filter=*LocalBitmapSubtitleFixture*", env=case, timeout=60)


def run_android(args, fixtures):
    adb = ["adb", "-s", args.serial] if args.serial else ["adb"]
    run(*adb, "get-state", timeout=10)
    run("autoninja", "-C", args.out, "AvpDemo", "AvpPlaybackTest")
    for apk in ("AvpDemo", "AvpPlaybackTest"):
        run(*adb, "install", "-r", args.out / "apks" / f"{apk}.apk", timeout=120)

    fixture = fixtures / "avp-seek.mp4"
    if args.mode.startswith("overlay"):
        srt = fixtures / "overlay.srt"
        srt.write_text("1\n00:00:00,000 --> 00:00:28,000\nVisible subtitle\n", encoding="utf-8")
        subtitle = srt
        if args.mode == "overlay-bitmap":
            subtitle = fixtures / "overlay.ass"
            subtitle.write_text(
                "[Script Info]\nScriptType: v4.00+\nPlayResX: 640\nPlayResY: 360\n"
                "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                "Dialogue: 0,0:00:00.00,0:00:28.00,Default,,0,0,0,,"
                r"{\pos(280,300)\an7\p1\bord0\shad0}m 0 0 l 80 0 80 24 0 24" "\n",
                encoding="utf-8",
            )
        fixture = fixtures / "overlay.mkv"
        ffmpeg("-f", "lavfi", "-i", "color=c=black:size=320x180:rate=25", "-i", srt,
               "-i", subtitle, "-map", "0:v", "-map", "1:s", "-map", "2:s", "-t", "30",
               "-c:v", "libx264", "-threads:v", "1", "-c:s", "copy",
               "-metadata:s:s:0", "language=zho", "-metadata:s:s:1", "language=eng",
               "-disposition:s:0", "default", "-disposition:s:1", "0", fixture)
    else:
        make_video(fixture, 12, audio=True)
    cache_name = f"avp-{fixtures.name}{fixture.suffix}"
    # Copy straight into the test target's cache. No shared-storage permissions are needed.
    try:
        with fixture.open("rb") as data:
            run(*adb, "shell", "-T", f"run-as {APP} sh -c 'cat > cache/{cache_name}'",
                stdin=data, timeout=30)
        print(f"\n=== Android {args.mode} ===", flush=True)
        # The device log buffer can wrap during the stress run.
        with tempfile.TemporaryFile(mode="w+") as audio_log:
            logcat = subprocess.Popen(
                [*adb, "logcat", "-v", "threadtime", "-T", "1", "-s",
                 "DefaultAudioSink:I"], stdout=audio_log)
            try:
                result = subprocess.run(
                    [*adb, "shell", "am", "instrument", "-w", "-e", "mode",
                     args.mode, "-e", "seeks", str(args.seeks), "-e", "fixture",
                     cache_name, INSTRUMENTATION],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                    timeout=90 + args.seeks * 0.2)
            finally:
                logcat.terminate()
                logcat.wait(timeout=10)
            audio_log.seek(0)
            logs = audio_log.read()
        print(result.stdout, flush=True)
        pid = re.search(r"^INSTRUMENTATION_RESULT: player_pid=(\d+)\s*$",
                        result.stdout, re.MULTILINE)
        if (result.returncode or not pid
                or "INSTRUMENTATION_RESULT: avp_result=complete" not in result.stdout
                or "INSTRUMENTATION_CODE: -1" not in result.stdout):
            raise RuntimeError("Android playback test failed or the player process exited")

        if args.mode.startswith("overlay"):
            print("PASS: selected subtitle visible over SurfaceView", flush=True)
            return

        tracks = re.findall(
            rf"^\S+\s+\S+\s+{pid[1]}\s+\d+\s+I DefaultAudioSink:\s+"
            r"AudioTrack created: .* offloaded=(true|false)", logs, re.MULTILINE)
        expected = "true" if args.mode == "offload" else "false"
        if set(tracks) != {expected}:
            raise RuntimeError(f"Could not verify {args.mode} AudioTrack; "
                               f"observed offloaded={tracks}")
        print(f"PASS: {args.mode}, verified AudioTrack offloaded={expected}", flush=True)
    finally:
        subprocess.run([*adb, "shell", "run-as", APP, "rm", "-f", f"cache/{cache_name}"],
                       timeout=10, check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="platform", required=True)
    host = commands.add_parser("host", help="run Linux playback tests")
    host.add_argument("--out", type=Path, default=WORKSPACE / "out/Default")
    host.add_argument("--subtitle-fixtures", type=Path,
                      help="path to the optional subtitle_tests sample directory")
    android = commands.add_parser("android", help="run Android device seek stress")
    android.add_argument("--out", type=Path, default=WORKSPACE / "out/Debug_arm64")
    android.add_argument("--serial", help="adb device serial (or set ANDROID_SERIAL)")
    android.add_argument("--mode", choices=("pcm", "offload", "overlay", "overlay-bitmap"), default="pcm")
    android.add_argument("--seeks", type=int, default=160)
    args = parser.parse_args()
    args.out = args.out.resolve()
    if args.platform == "android" and args.seeks < 1:
        parser.error("--seeks must be positive")

    try:
        with tempfile.TemporaryDirectory(prefix="avp-integration-") as directory:
            fixtures = Path(directory)
            if args.platform == "host":
                run_host(args, fixtures)
            else:
                run_android(args, fixtures)
    except (OSError, subprocess.SubprocessError, RuntimeError) as error:
        parser.exit(1, f"FAIL: {error}\n")


if __name__ == "__main__":
    main()
