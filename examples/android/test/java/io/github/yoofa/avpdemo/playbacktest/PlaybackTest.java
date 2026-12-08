// Copyright (C) 2026 youfa.song <vsyfar@gmail.com>

package io.github.yoofa.avpdemo.playbacktest;

import android.app.Activity;
import android.app.Instrumentation;
import android.graphics.ImageFormat;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import io.github.yoofa.avp.AvpPlayer;
import io.github.yoofa.avp.SeekMode;

import java.io.File;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.BooleanSupplier;

/** Exercises the real AVP SDK, MediaCodec surface and AudioTrack on a device. */
public final class PlaybackTest extends Instrumentation {
    private static final int FINAL_TARGET_MS = 4600;
    private static final int FINAL_KEYFRAME_MS = 4000;

    private final AtomicBoolean prepared = new AtomicBoolean();
    private final AtomicBoolean completed = new AtomicBoolean();
    private final AtomicInteger seekCallbacks = new AtomicInteger();
    private final AtomicInteger frames = new AtomicInteger();
    private final AtomicInteger playerError = new AtomicInteger();
    private Bundle arguments;

    @Override
    public void onCreate(Bundle arguments) {
        super.onCreate(arguments);
        this.arguments = arguments;
        start();
    }

    @Override
    public void onStart() {
        Bundle result = new Bundle();
        result.putInt("player_pid", Process.myPid());
        try {
            boolean offload = "offload".equals(arguments.getString("mode"));
            int count = Integer.parseInt(arguments.getString("seeks"));
            File fixture =
                    new File(getTargetContext().getCacheDir(), arguments.getString("fixture"));
            exercisePlayer(fixture, offload, count, result);
            result.putString("avp_result", "complete");
            finish(Activity.RESULT_OK, result);
        } catch (Exception | AssertionError error) {
            result.putString("avp_result", "FAIL");
            result.putString("stream", "\n" + Log.getStackTraceString(error));
            finish(Activity.RESULT_CANCELED, result);
        }
    }

    private void exercisePlayer(File fixture, boolean offload, int count, Bundle result)
            throws InterruptedException {
        HandlerThread imageThread = new HandlerThread("PlaybackTestImages");
        imageThread.start();
        try (ImageReader reader = ImageReader.newInstance(320, 180, ImageFormat.PRIVATE, 4)) {
            reader.setOnImageAvailableListener(
                    source -> {
                        try (Image image = source.acquireLatestImage()) {
                            if (image != null) frames.incrementAndGet();
                        }
                    },
                    new Handler(imageThread.getLooper()));
            AvpPlayer player =
                    new AvpPlayer.Builder(getTargetContext())
                            .setTunnelPlaybackConfig(
                                    "true".equals(arguments.getString("prefer_tunnel"))
                                            ? AvpPlayer.TUNNEL_PLAYBACK_PREFER
                                            : AvpPlayer.TUNNEL_PLAYBACK_OFF)
                            .setAudioPassthroughPolicy(
                                    offload
                                            ? AvpPlayer.PASSTHROUGH_PREFER_PASSTHROUGH
                                            : AvpPlayer.PASSTHROUGH_ALWAYS_PCM)
                            .build();
            try {
                player.setOnPreparedListener(p -> prepared.set(true));
                player.setOnSeekCompleteListener(p -> seekCallbacks.incrementAndGet());
                player.setOnCompletionListener(p -> completed.set(true));
                player.setOnErrorListener(
                        (p, error) -> {
                            playerError.set(error);
                            return true;
                        });
                player.setSurface(reader.getSurface());
                player.setDataSource(fixture.getPath());
                player.prepare();
                await("prepared callback", player, prepared::get);
                if (player.getDuration() < 12000 || player.getDuration() > 12050) {
                    throw new AssertionError(
                            "Unexpected fixture duration: " + player.getDuration());
                }
                player.start();
                await(
                        "startup frames and clock",
                        player,
                        () -> frames.get() > 0 && player.getCurrentPosition() >= 350);

                int[] targets = {2300, 8300, 550, 10300, 6300, 2300};
                for (int i = 0; i < count; ++i) {
                    checkPlayback();
                    player.seekTo(targets[i % targets.length], SeekMode.SEEK_CLOSEST_SYNC);
                    SystemClock.sleep(55 + ((i * 17) % 105));
                }

                player.pause();
                await("paused state", player, () -> !player.isPlaying());
                int beforeSeek = seekCallbacks.get();
                int framesBeforeSeek = frames.get();
                player.seekTo(FINAL_TARGET_MS, SeekMode.SEEK_CLOSEST_SYNC);
                await(
                        "final seek callback and paused preview at 4000ms",
                        player,
                        () ->
                                seekCallbacks.get() > beforeSeek
                                        && frames.get() > framesBeforeSeek
                                        && player.getCurrentPosition() == FINAL_KEYFRAME_MS);
                int previewFrames = frames.get();
                player.resume();
                await(
                        "clock and video advance from 4000ms",
                        player,
                        () ->
                                player.getCurrentPosition() >= FINAL_KEYFRAME_MS + 350
                                        && player.getCurrentPosition() < FINAL_KEYFRAME_MS + 2000
                                        && frames.get() > previewFrames);
                result.putInt("submitted_seeks", count + 1);
                result.putInt("seek_callbacks", seekCallbacks.get());
                result.putInt("resumed_position_ms", player.getCurrentPosition());
                result.putInt("video_samples", frames.get());
            } finally {
                player.release();
                reader.setOnImageAvailableListener(null, null);
                imageThread.quitSafely();
                imageThread.join();
            }
        } finally {
            imageThread.quitSafely();
        }
    }

    private void await(String stage, AvpPlayer player, BooleanSupplier condition) {
        long deadline = SystemClock.elapsedRealtime() + 10000;
        do {
            checkPlayback();
            if (condition.getAsBoolean()) return;
            SystemClock.sleep(10);
        } while (SystemClock.elapsedRealtime() < deadline);
        throw new AssertionError(
                "Timed out waiting for "
                        + stage
                        + ", position="
                        + player.getCurrentPosition()
                        + ", frames="
                        + frames.get()
                        + ", seek callbacks="
                        + seekCallbacks.get());
    }

    private void checkPlayback() {
        if (playerError.get() != 0 || completed.get()) {
            throw new AssertionError(
                    "Unexpected playback stop: error="
                            + playerError.get()
                            + ", completed="
                            + completed.get());
        }
    }
}
