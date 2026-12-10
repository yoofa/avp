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
from threading import Thread


WORKSPACE = Path(__file__).resolve().parents[2]
APP = "io.github.yoofa.avpdemo"
INSTRUMENTATION = f"{APP}.playbacktest/.PlaybackTest"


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
    signature = b"\xb5\x00\x31GA94\x03"
    for segment in source.glob("*.ts"):
        if not repair_dtvcc:
            ffmpeg("-i", segment, "-map", "0:v:0", "-c", "copy", target / segment.name)
            continue
        data = bytearray(segment.read_bytes())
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
        if starts != 6 or continuations != 37:
            raise ValueError(f"{segment}: unexpected DTVCC fixture layout")
        with tempfile.NamedTemporaryFile(suffix=".ts") as corrected:
            corrected.write(data)
            corrected.flush()
            ffmpeg("-i", corrected.name, "-map", "0:v:0", "-c", "copy",
                   target / segment.name)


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
    handler = partial(SimpleHTTPRequestHandler, directory=fixtures)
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
                                  "webvtt-live"):
                    print(f"\n=== HLS subtitles ({rendition}) ===", flush=True)
                    env["AVP_TEST_HLS_SUBTITLE_URL"] = (
                        f"http://127.0.0.1:{server.server_port}/"
                        f"{rendition}/master.m3u8"
                    )
                    run(binary, "--gtest_filter=*HlsSubtitleRendition*",
                        env=env, timeout=60)
                for path in ("closed-caption-608", "closed-caption-708"):
                    env["AVP_TEST_HLS_CAPTIONS_URL"] = (
                        f"http://127.0.0.1:{server.server_port}/{path}/master.m3u8"
                    )
                    run(binary, "--gtest_filter=*HlsInBandCaptions*",
                        env=env, timeout=60)
        finally:
            server.shutdown()
            thread.join()

    if args.subtitle_fixtures:
        root = args.subtitle_fixtures.resolve()
        sidecar_video = fixtures / "subtitle-preview.mp4"
        ffmpeg("-i", seek_mp4, "-c:v", "libx264", "-threads:v", "1",
               "-g", "1", sidecar_video)
        examples = (
            ("mkv/ass_fonts.mkv", None, "ass"),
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
