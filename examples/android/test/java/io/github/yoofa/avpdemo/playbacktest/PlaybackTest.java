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
            if (arguments.getString("mode", "").startsWith("overlay")) exerciseOverlay(fixture);
            else exercisePlayer(fixture, offload, count, result);
            result.putString("avp_result", "complete");
            finish(Activity.RESULT_OK, result);
        } catch (Exception | AssertionError error) {
            result.putString("avp_result", "FAIL");
            result.putString("stream", "\n" + Log.getStackTraceString(error));
            finish(Activity.RESULT_CANCELED, result);
        }
    }

    // A private display exercises SurfaceView composition without taking the user's screen.
    private void exerciseOverlay(File fixture) throws InterruptedException {
        int width = 640;
        int height = 360;
        android.hardware.display.DisplayManager manager =
                getTargetContext().getSystemService(android.hardware.display.DisplayManager.class);
        HandlerThread images = new HandlerThread("SubtitleDisplay");
        images.start();
        AtomicInteger whitePixels = new AtomicInteger(-1);
        try (ImageReader reader =
                ImageReader.newInstance(width, height, android.graphics.PixelFormat.RGBA_8888, 3)) {
            reader.setOnImageAvailableListener(
                    r -> {
                        try (Image image = r.acquireLatestImage()) {
                            if (image == null) return;
                            Image.Plane plane = image.getPlanes()[0];
                            java.nio.ByteBuffer data = plane.getBuffer();
                            int pixels = 0;
                            for (int y = height * 83 / 100; y < height * 96 / 100; y++)
                                for (int x = width / 4; x < width * 3 / 4; x++) {
                                    int n = y * plane.getRowStride() + x * plane.getPixelStride();
                                    if ((data.get(n) & 255) > 220
                                            && (data.get(n + 1) & 255) > 220
                                            && (data.get(n + 2) & 255) > 220) pixels++;
                                }
                            whitePixels.set(pixels);
                        }
                    },
                    new Handler(images.getLooper()));
            android.hardware.display.VirtualDisplay display =
                    manager.createVirtualDisplay(
                            "AVP subtitle test",
                            width,
                            height,
                            160,
                            reader.getSurface(),
                            android.hardware.display.DisplayManager
                                            .VIRTUAL_DISPLAY_FLAG_PRESENTATION
                                    | android.hardware.display.DisplayManager
                                            .VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY);
            if (display == null) throw new AssertionError("Cannot create private display");
            AvpPlayer player =
                    new AvpPlayer.Builder(getTargetContext())
                            .setPreferredSubtitleLanguages("en-US", "eng")
                            .build();
            android.app.Presentation[] window = new android.app.Presentation[1];
            try {
                player.setOnPreparedListener(p -> prepared.set(true));
                player.setOnErrorListener(
                        (p, e) -> {
                            playerError.set(e);
                            return true;
                        });
                java.util.concurrent.CountDownLatch surfaceReady =
                        new java.util.concurrent.CountDownLatch(1);
                runOnMainSync(
                        () -> {
                            window[0] =
                                    new android.app.Presentation(
                                            getTargetContext(), display.getDisplay());
                            android.content.Context context = window[0].getContext();
                            android.widget.FrameLayout root =
                                    new android.widget.FrameLayout(context);
                            android.view.SurfaceView surface =
                                    new android.view.SurfaceView(context);
                            io.github.yoofa.avp.SubtitleView view =
                                    new io.github.yoofa.avp.SubtitleView(context, null);
                            root.addView(
                                    surface, new android.widget.FrameLayout.LayoutParams(-1, -1));
                            root.addView(view, new android.widget.FrameLayout.LayoutParams(-1, -1));
                            root.setBackgroundColor(android.graphics.Color.BLACK);
                            window[0].setContentView(root);
                            android.view.Window w = window[0].getWindow();
                            w.addFlags(android.view.WindowManager.LayoutParams.FLAG_FULLSCREEN);
                            w.getDecorView()
                                    .setSystemUiVisibility(
                                            android.view.View.SYSTEM_UI_FLAG_FULLSCREEN
                                                    | android.view.View
                                                            .SYSTEM_UI_FLAG_HIDE_NAVIGATION
                                                    | android.view.View
                                                            .SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
                            player.setSubtitleOutput(view);
                            surface.getHolder()
                                    .addCallback(
                                            new android.view.SurfaceHolder.Callback() {
                                                @Override
                                                public void surfaceCreated(
                                                        android.view.SurfaceHolder holder) {
                                                    player.setSurface(holder.getSurface());
                                                    surfaceReady.countDown();
                                                }

                                                @Override
                                                public void surfaceChanged(
                                                        android.view.SurfaceHolder holder,
                                                        int format,
                                                        int w,
                                                        int h) {}

                                                @Override
                                                public void surfaceDestroyed(
                                                        android.view.SurfaceHolder holder) {}
                                            });
                            window[0].show();
                        });
                if (!surfaceReady.await(5, java.util.concurrent.TimeUnit.SECONDS))
                    throw new AssertionError("Missing surface");
                player.setDataSource(fixture.getPath());
                player.prepare();
                await("prepared", player, prepared::get);
                if (!player.getTrackInfo(2).isSelected())
                    throw new AssertionError(
                            "Preferred embedded subtitle was not selected on prepare");
                player.start();
                await(
                        "default subtitle rendered with advancing clock",
                        player,
                        () -> player.getCurrentPosition() > 250 && whitePixels.get() > 30);
                player.pause();
                await("pause", player, () -> !player.isPlaying());
                if (!player.trySelectTrack(2, false)) throw new AssertionError("Deselect subtitle");
                await("cleared subtitle pixels", player, () -> whitePixels.get() == 0);
                if (!player.trySelectTrack(2, true))
                    throw new AssertionError("Select embedded subtitle");
                await(
                        "visible subtitle over paused SurfaceView",
                        player,
                        () -> whitePixels.get() > 30);
            } finally {
                runOnMainSync(
                        () -> {
                            player.setSubtitleOutput(null);
                            if (window[0] != null) window[0].dismiss();
                        });
                player.release();
                display.release();
                reader.setOnImageAvailableListener(null, null);
            }
        } finally {
            images.quitSafely();
            images.join();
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
