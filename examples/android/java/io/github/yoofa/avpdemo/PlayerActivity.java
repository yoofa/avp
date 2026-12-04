package io.github.yoofa.avpdemo;

import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.util.Log;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityManager;
import android.widget.FrameLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import io.github.yoofa.AveConfig;
import io.github.yoofa.avp.AvpPlayer;
import io.github.yoofa.avp.SeekMode;
import io.github.yoofa.avp.TrackInfo;
import io.github.yoofa.media.MediaFormat;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Fullscreen AVP player with touch and directional controls. */
public class PlayerActivity extends AppCompatActivity {
    public static final String EXTRA_FILE_PATH = "file_path";
    public static final String EXTRA_AUDIO_ONLY = "audio_only";

    private static final String TAG = "PlayerActivity";
    private static final float[] PLAYBACK_RATES = {0.5f, 0.75f, 1f, 1.25f, 1.5f, 2f};
    private static final int SKIP_MS = 10_000;
    private static final long CONTROL_HIDE_DELAY_MS = 5_000;
    private static final long POSITION_UPDATE_INTERVAL_MS = 500;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private FrameLayout root;
    private SurfaceView surfaceView;
    private View topBar;
    private View controls;
    private TextView title;
    private TextView status;
    private TextView position;
    private TextView duration;
    private MaterialButton playPause;
    private SeekBar timeline;

    // Player ownership and UI state are confined to the main thread.
    private AvpPlayer player;
    private PlaybackSettings settings;
    private boolean audioOnly;
    private boolean prepared;
    private boolean started;
    private boolean playWhenReady = true;
    private boolean resumed;
    private boolean playing;
    private boolean completed;
    private boolean scrubbing;
    private boolean seeking;
    private boolean keyboardScrub;
    private boolean videoOnly;
    private float playbackRate = 1f;
    private int restorePosition;
    private int videoTrack = -1;
    private int audioTrack = -1;

    private final Runnable hideControls = () -> setControlsVisible(false);
    private final Runnable commitScrub = () -> seekTo(timeline.getProgress());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (savedInstanceState != null) {
            restorePosition = savedInstanceState.getInt("position");
            playWhenReady = savedInstanceState.getBoolean("play", true);
            playbackRate = savedInstanceState.getFloat("rate", 1f);
            videoTrack = savedInstanceState.getInt("video_track", -1);
            audioTrack = savedInstanceState.getInt("audio_track", -1);
        }
        getWindow()
                .addFlags(
                        WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                                | WindowManager.LayoutParams.FLAG_FULLSCREEN);
        setContentView(R.layout.activity_player);
        root = findViewById(R.id.playerRoot);
        surfaceView = findViewById(R.id.surfaceView);
        topBar = findViewById(R.id.topBar);
        controls = findViewById(R.id.controlsOverlay);
        title = findViewById(R.id.tvTitle);
        status = findViewById(R.id.playerStatus);
        position = findViewById(R.id.tvPosition);
        duration = findViewById(R.id.tvDuration);
        playPause = findViewById(R.id.btnPlayPause);
        timeline = findViewById(R.id.seekBar);

        Uri uri = getIntent().getData();
        String path = getIntent().getStringExtra(EXTRA_FILE_PATH);
        if (uri == null && (path == null || path.isEmpty())) {
            showError("No media source");
            findViewById(R.id.btnBack).setOnClickListener(v -> finish());
            return;
        }
        title.setText(mediaTitle(uri, path));
        settings = new PlaybackSettings(this);
        audioOnly = getIntent().getBooleanExtra(EXTRA_AUDIO_ONLY, false) || settings.audioOnly();
        setupControls();
        root.addOnLayoutChangeListener(
                (view, l, t, r, b, oldL, oldT, oldR, oldB) -> {
                    if (prepared && (r - l != oldR - oldL || b - t != oldB - oldT)) {
                        resizeSurface(player.getVideoWidth(), player.getVideoHeight());
                    }
                });
        if (audioOnly) {
            surfaceView.setVisibility(View.GONE);
            open(uri, path, null);
        } else {
            surfaceView
                    .getHolder()
                    .addCallback(
                            new SurfaceHolder.Callback() {
                                @Override
                                public void surfaceCreated(SurfaceHolder holder) {
                                    open(uri, path, holder.getSurface());
                                }

                                @Override
                                public void surfaceChanged(
                                        SurfaceHolder holder, int format, int width, int height) {}

                                @Override
                                public void surfaceDestroyed(SurfaceHolder holder) {
                                    restorePosition = playbackPosition();
                                    releasePlayer();
                                }
                            });
        }
    }

    private String mediaTitle(Uri uri, String path) {
        if (uri != null) {
            try (android.database.Cursor cursor =
                    getContentResolver()
                            .query(
                                    uri,
                                    new String[] {OpenableColumns.DISPLAY_NAME},
                                    null,
                                    null,
                                    null)) {
                if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0)) {
                    return cursor.getString(0);
                }
            } catch (RuntimeException e) {
                Log.w(TAG, "Could not read media display name", e);
            }
            return uri.getLastPathSegment();
        }
        String name = Uri.parse(path).getLastPathSegment();
        return name == null ? path : name;
    }

    private void open(Uri uri, String path, Surface surface) {
        status.setText(R.string.preparing);
        status.setVisibility(View.VISIBLE);
        try {
            AvpPlayer.Builder builder =
                    new AvpPlayer.Builder().setHttpProvider(new OkHttpHttpProvider(this));
            builder.setAudioPassthroughPolicy(settings.passthrough()).setAudioOnly(audioOnly);
            AvpPlayer opening = builder.build();
            player = opening;
            AveConfig.setSeekLogsEnabled(settings.seekLogsEnabled());
            if (uri != null) {
                try (AssetFileDescriptor file =
                        getContentResolver().openAssetFileDescriptor(uri, "r")) {
                    if (file == null || file.getLength() < 0) {
                        throw new IOException(
                                "Selected media requires a seekable file with a known size");
                    }
                    opening.setDataSource(
                            file.getParcelFileDescriptor().getFd(),
                            file.getStartOffset(),
                            file.getLength());
                }
            } else {
                opening.setDataSource(path);
            }
            if (surface != null) opening.setSurface(surface);

            opening.setOnPreparedListener(
                    p ->
                            onCurrentPlayer(
                                    p,
                                    () -> {
                                        videoTrack = applyTrackSelection(p, videoTrack);
                                        audioTrack = applyTrackSelection(p, audioTrack);
                                        prepared = true;
                                        videoOnly = !audioOnly && isVideoOnly(p);
                                        if (videoOnly) p.setPlaybackRate(playbackRate);
                                        status.setVisibility(View.GONE);
                                        int length = p.getDuration();
                                        timeline.setMax(Math.max(0, length));
                                        timeline.setKeyProgressIncrement(
                                                Math.max(1, Math.min(SKIP_MS, length / 20)));
                                        duration.setText(
                                                length > 0
                                                        ? formatTime(length)
                                                        : getString(R.string.unknown_duration));
                                        if (restorePosition > 0 && length > 0)
                                            seekTo(restorePosition);
                                        restorePosition = 0;
                                        updatePlaying();
                                        refreshControls();
                                        View focused = getCurrentFocus();
                                        if (!root.isInTouchMode()
                                                && (focused == null
                                                        || focused.getId() == R.id.btnBack)) {
                                            playPause.requestFocus();
                                        }
                                        refreshPosition.run();
                                    }));
            opening.setOnCompletionListener(
                    p ->
                            onCurrentPlayer(
                                    p,
                                    () -> {
                                        completed = true;
                                        playWhenReady = false;
                                        updatePlaying();
                                        updatePosition(timeline.getMax());
                                        setControlsVisible(true);
                                    }));
            opening.setOnSeekCompleteListener(
                    p ->
                            onCurrentPlayer(
                                    p,
                                    () -> {
                                        seeking = false;
                                        if (!scrubbing && !keyboardScrub) {
                                            updatePosition(p.getCurrentPosition());
                                        }
                                        scheduleHide();
                                    }));
            opening.setOnErrorListener(
                    (p, error) -> {
                        onCurrentPlayer(p, () -> showError("Playback error (" + error + ")"));
                        return true;
                    });
            opening.setOnVideoSizeChangedListener(
                    (p, width, height) -> onCurrentPlayer(p, () -> resizeSurface(width, height)));
            opening.setOnBufferingUpdateListener(
                    (p, percent) ->
                            onCurrentPlayer(
                                    p,
                                    () ->
                                            timeline.setSecondaryProgress(
                                                    (int)
                                                            ((long) timeline.getMax()
                                                                    * percent
                                                                    / 100))));
            opening.prepare();
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "Could not open media", e);
            showError("Could not open media");
        }
    }

    private void onCurrentPlayer(AvpPlayer source, Runnable callback) {
        // Native callbacks run on a looper that release() joins.
        handler.post(
                () -> {
                    if (player == source) callback.run();
                });
    }

    private void setupControls() {
        surfaceView.setOnClickListener(v -> setControlsVisible(!controlsVisible()));
        surfaceView.setFocusable(false);
        root.setOnClickListener(v -> setControlsVisible(!controlsVisible()));
        root.setFocusable(false);
        findViewById(R.id.btnBack).setOnClickListener(v -> finish());
        playPause.setOnClickListener(v -> togglePlayback());
        findViewById(R.id.btnRewind).setOnClickListener(v -> skip(-SKIP_MS));
        findViewById(R.id.btnForward).setOnClickListener(v -> skip(SKIP_MS));
        findViewById(R.id.btnTracks).setOnClickListener(v -> showTrackTypes());
        findViewById(R.id.btnInfo).setOnClickListener(v -> showMediaDetails());
        findViewById(R.id.btnSpeed).setOnClickListener(v -> showPlaybackSpeed());

        timeline.setOnSeekBarChangeListener(
                new SeekBar.OnSeekBarChangeListener() {
                    @Override
                    public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                        if (!fromUser) return;
                        position.setText(formatTime(progress));
                        if (!scrubbing) {
                            keyboardScrub = true;
                            handler.removeCallbacks(commitScrub);
                            handler.postDelayed(commitScrub, 250);
                        }
                        scheduleHide();
                    }

                    @Override
                    public void onStartTrackingTouch(SeekBar bar) {
                        scrubbing = true;
                        handler.removeCallbacks(commitScrub);
                        scheduleHide();
                    }

                    @Override
                    public void onStopTrackingTouch(SeekBar bar) {
                        scrubbing = false;
                        seekTo(bar.getProgress());
                    }
                });
        refreshControls();
    }

    private boolean isVideoOnly(AvpPlayer p) {
        boolean hasVideo = false;
        for (int index = 0, count = p.getTrackCount(); index < count; index++) {
            TrackInfo track = p.getTrackInfo(index);
            if (track == null) continue;
            if (track.getTrackType() == TrackInfo.MEDIA_TRACK_TYPE_AUDIO) return false;
            hasVideo |= track.getTrackType() == TrackInfo.MEDIA_TRACK_TYPE_VIDEO;
        }
        return hasVideo;
    }

    private void showPlaybackSpeed() {
        MaterialAlertDialogBuilder dialog =
                new MaterialAlertDialogBuilder(this).setTitle(R.string.playback_speed);
        if (videoOnly) {
            String[] labels = new String[PLAYBACK_RATES.length];
            int selected = 0;
            for (int i = 0; i < PLAYBACK_RATES.length; i++) {
                labels[i] = formatRate(PLAYBACK_RATES[i]);
                if (PLAYBACK_RATES[i] == playbackRate) selected = i;
            }
            dialog.setSingleChoiceItems(
                    labels,
                    selected,
                    (window, choice) -> {
                        playbackRate = PLAYBACK_RATES[choice];
                        player.setPlaybackRate(playbackRate);
                        refreshControls();
                        window.dismiss();
                    });
        } else {
            dialog.setMessage("Playback speed can be changed for video without an audio track.");
        }
        dialog.setPositiveButton("Done", null).show();
    }

    private static String formatRate(float rate) {
        return rate == (int) rate ? (int) rate + "×" : rate + "×";
    }

    private int applyTrackSelection(AvpPlayer p, int track) {
        if (track < 0 || p.trySelectTrack(track, true)) return track;
        Toast.makeText(
                        this,
                        "This source could not select track " + (track + 1),
                        Toast.LENGTH_SHORT)
                .show();
        return -1;
    }

    private void showTrackTypes() {
        new MaterialAlertDialogBuilder(this)
                .setTitle("Media tracks")
                .setItems(
                        new String[] {"Video", "Audio", "Subtitles"},
                        (dialog, choice) -> {
                            int[] types = {
                                TrackInfo.MEDIA_TRACK_TYPE_VIDEO,
                                TrackInfo.MEDIA_TRACK_TYPE_AUDIO,
                                TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE
                            };
                            showTracks(types[choice]);
                        })
                .setNegativeButton("Close", null)
                .show();
    }

    private void showTracks(int type) {
        if (!prepared) return;
        String title =
                type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO
                        ? "Video"
                        : type == TrackInfo.MEDIA_TRACK_TYPE_AUDIO ? "Audio" : "Subtitles";
        List<TrackInfo> tracks = new ArrayList<>();
        for (int index = 0, count = player.getTrackCount(); index < count; index++) {
            TrackInfo track = player.getTrackInfo(index);
            if (track != null && matchesTrackType(track, type)) tracks.add(track);
        }
        MaterialAlertDialogBuilder dialog =
                new MaterialAlertDialogBuilder(this)
                        .setTitle(title)
                        .setNegativeButton("Close", null);
        if (tracks.isEmpty()) {
            dialog.setMessage("No tracks");
        } else if (type == TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE
                || (audioOnly && type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO)
                || timeline.getMax() == 0
                || tracks.size() == 1) {
            StringBuilder details = new StringBuilder();
            for (TrackInfo track : tracks) details.append(trackLabel(track)).append('\n');
            if (type == TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE) {
                details.append("\nSubtitle output is unavailable in this build.");
            } else if (audioOnly && type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO) {
                details.append("\nAudio-only playback is enabled.");
            } else if (timeline.getMax() == 0 && tracks.size() > 1) {
                details.append("\nTrack selection requires a seekable source.");
            }
            dialog.setMessage(details.toString().trim());
        } else {
            String[] labels = new String[tracks.size() + 1];
            labels[0] = "Default";
            int track = type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO ? videoTrack : audioTrack;
            for (int i = 0; i < tracks.size(); i++) {
                labels[i + 1] = trackLabel(tracks.get(i));
            }
            int selected = selectedTrackChoice(tracks, track);
            dialog.setSingleChoiceItems(
                    labels,
                    selected,
                    (window, choice) -> {
                        window.dismiss();
                        if (choice != selected) {
                            selectTrack(
                                    type,
                                    choice == 0 ? -1 : tracks.get(choice - 1).getTrackIndex());
                        }
                    });
        }
        dialog.show();
    }

    private static int selectedTrackChoice(List<TrackInfo> tracks, int selectedTrack) {
        for (int i = 0; i < tracks.size(); i++) {
            if (tracks.get(i).getTrackIndex() == selectedTrack) return i + 1;
        }
        return 0;
    }

    private void selectTrack(int type, int index) {
        if (!prepared) return;
        if (type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO) {
            videoTrack = index;
        } else {
            audioTrack = index;
        }
        restorePosition = playbackPosition();
        releasePlayer();
        setControlsVisible(true);
        Surface surface = audioOnly ? null : surfaceView.getHolder().getSurface();
        open(getIntent().getData(), getIntent().getStringExtra(EXTRA_FILE_PATH), surface);
    }

    private void showMediaDetails() {
        StringBuilder details = new StringBuilder();
        details.append(title.getText()).append("\n\n");
        if (timeline.getMax() > 0) {
            details.append("Duration: ").append(duration.getText()).append('\n');
        }
        int width = player.getVideoWidth();
        int height = player.getVideoHeight();
        if (!audioOnly && width > 0 && height > 0) {
            details.append("Video output: ")
                    .append(width)
                    .append(" × ")
                    .append(height)
                    .append('\n');
        }
        details.append("Playback speed: ")
                .append(formatRate(videoOnly ? playbackRate : 1f))
                .append("\n\n");
        appendTracks(details, "Video", TrackInfo.MEDIA_TRACK_TYPE_VIDEO);
        appendTracks(details, "Audio", TrackInfo.MEDIA_TRACK_TYPE_AUDIO);
        appendTracks(details, "Subtitles", TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE);
        new MaterialAlertDialogBuilder(this)
                .setTitle(R.string.playback_info)
                .setMessage(details.toString().trim())
                .setPositiveButton("Done", null)
                .show();
    }

    private static boolean matchesTrackType(TrackInfo track, int type) {
        return track.getTrackType() == type
                || (type == TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE
                        && track.getTrackType() == TrackInfo.MEDIA_TRACK_TYPE_TIMED_TEXT);
    }

    private static String trackLabel(TrackInfo track) {
        String label = "Track " + (track.getTrackIndex() + 1);
        if (track.getMimeType() != null) label += "  ·  " + track.getMimeType();
        MediaFormat format = track.getFormat();
        if (format != null && format.getWidth() > 0 && format.getHeight() > 0) {
            label += "  ·  " + format.getWidth() + " × " + format.getHeight();
        }
        if (format != null && format.getSampleRate() > 0) {
            label += "  ·  " + format.getSampleRate() + " Hz";
        }
        if (track.getLanguage() != null) label += "  ·  " + track.getLanguage();
        return label;
    }

    private void appendTracks(StringBuilder details, String label, int type) {
        details.append(label).append('\n');
        boolean found = false;
        for (int index = 0, count = player.getTrackCount(); index < count; index++) {
            TrackInfo track = player.getTrackInfo(index);
            if (track == null || !matchesTrackType(track, type)) continue;
            found = true;
            details.append(trackLabel(track)).append('\n');
        }
        if (!found) details.append("  None\n");
        details.append('\n');
    }

    private void togglePlayback() {
        if (!prepared) return;
        playWhenReady = !playWhenReady;
        if (playWhenReady) completed = false;
        updatePlaying();
        setControlsVisible(true);
    }

    private void updatePlaying() {
        boolean shouldPlay = prepared && resumed && playWhenReady;
        if (playing != shouldPlay) {
            playing = shouldPlay;
            if (playing) {
                player.start();
                started = true;
            } else if (!completed) {
                player.pause();
            }
        }
        refreshControls();
        scheduleHide();
    }

    private void seekTo(int target) {
        keyboardScrub = false;
        handler.removeCallbacks(commitScrub);
        if (!prepared || timeline.getMax() <= 0) return;
        seeking = true;
        completed = false;
        updatePosition(target);
        player.seekTo(target, SeekMode.SEEK_CLOSEST_SYNC);
        scheduleHide();
    }

    private void skip(int delta) {
        if (timeline.isEnabled()) {
            int target =
                    (int)
                            Math.max(
                                    0,
                                    Math.min(
                                            (long) timeline.getMax(),
                                            (long) timeline.getProgress() + delta));
            seekTo(target);
        }
        setControlsVisible(true);
    }

    private final Runnable refreshPosition =
            new Runnable() {
                @Override
                public void run() {
                    if (!prepared) return;
                    if (playing && !seeking && !scrubbing && !keyboardScrub) {
                        updatePosition(player.getCurrentPosition());
                    }
                    handler.postDelayed(this, POSITION_UPDATE_INTERVAL_MS);
                }
            };

    private void updatePosition(int ms) {
        timeline.setProgress(Math.max(0, ms));
        position.setText(formatTime(ms));
    }

    private int playbackPosition() {
        if (prepared && started) {
            return completed ? 0 : Math.max(0, player.getCurrentPosition());
        }
        return restorePosition;
    }

    private void refreshControls() {
        boolean seekable = prepared && timeline.getMax() > 0;
        timeline.setEnabled(seekable);
        findViewById(R.id.btnRewind).setEnabled(seekable);
        findViewById(R.id.btnForward).setEnabled(seekable);
        findViewById(R.id.btnTracks).setEnabled(prepared);
        TextView speed = findViewById(R.id.btnSpeed);
        speed.setEnabled(prepared);
        speed.setText(formatRate(videoOnly ? playbackRate : 1f));
        speed.setContentDescription(getString(R.string.playback_speed_value, speed.getText()));
        findViewById(R.id.btnInfo).setEnabled(prepared);
        playPause.setEnabled(prepared);
        playPause.setIconResource(
                playing
                        ? R.drawable.ic_pause
                        : completed ? R.drawable.ic_replay : R.drawable.ic_play);
        playPause.setContentDescription(
                getString(playing ? R.string.pause : completed ? R.string.replay : R.string.play));
    }

    private boolean controlsVisible() {
        return controls.getVisibility() == View.VISIBLE;
    }

    private void setControlsVisible(boolean visible) {
        controls.setVisibility(visible ? View.VISIBLE : View.GONE);
        topBar.setVisibility(visible ? View.VISIBLE : View.GONE);
        scheduleHide();
    }

    private void scheduleHide() {
        handler.removeCallbacks(hideControls);
        if (playing
                && hasWindowFocus()
                && controlsVisible()
                && !scrubbing
                && !keyboardScrub
                && !seeking
                && !getSystemService(AccessibilityManager.class).isTouchExplorationEnabled()) {
            handler.postDelayed(hideControls, CONTROL_HIDE_DELAY_MS);
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        int key = event.getKeyCode();
        if (key == KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE
                || key == KeyEvent.KEYCODE_MEDIA_PLAY
                || key == KeyEvent.KEYCODE_MEDIA_PAUSE) {
            if (event.getAction() == KeyEvent.ACTION_UP
                    && (key == KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE
                            || (key == KeyEvent.KEYCODE_MEDIA_PLAY && !playing)
                            || (key == KeyEvent.KEYCODE_MEDIA_PAUSE && playing))) {
                togglePlayback();
            }
            return true;
        }
        if (key == KeyEvent.KEYCODE_MEDIA_REWIND || key == KeyEvent.KEYCODE_MEDIA_FAST_FORWARD) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                skip(key == KeyEvent.KEYCODE_MEDIA_REWIND ? -SKIP_MS : SKIP_MS);
            }
            return true;
        }
        boolean activate = key == KeyEvent.KEYCODE_DPAD_CENTER || key == KeyEvent.KEYCODE_ENTER;
        boolean directional = key >= KeyEvent.KEYCODE_DPAD_UP && key <= KeyEvent.KEYCODE_DPAD_RIGHT;
        if ((activate || directional) && !controlsVisible()) {
            if (event.getAction() == KeyEvent.ACTION_UP) {
                setControlsVisible(true);
                playPause.requestFocus();
            }
            return true;
        }
        if (activate || directional) scheduleHide();
        return super.dispatchKeyEvent(event);
    }

    @Override
    public void onBackPressed() {
        if (playing && controlsVisible()) {
            setControlsVisible(false);
        } else {
            super.onBackPressed();
        }
    }

    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) {
            getWindow()
                    .getDecorView()
                    .setSystemUiVisibility(
                            View.SYSTEM_UI_FLAG_FULLSCREEN
                                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
        scheduleHide();
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        updatePlaying();
    }

    @Override
    protected void onPause() {
        resumed = false;
        updatePlaying();
        super.onPause();
    }

    @Override
    protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putInt("position", playbackPosition());
        state.putBoolean("play", playWhenReady);
        state.putFloat("rate", playbackRate);
        state.putInt("video_track", videoTrack);
        state.putInt("audio_track", audioTrack);
    }

    @Override
    protected void onDestroy() {
        releasePlayer();
        super.onDestroy();
    }

    private void showError(String message) {
        releasePlayer();
        status.setText(message);
        status.setVisibility(View.VISIBLE);
        setControlsVisible(true);
    }

    private void releasePlayer() {
        handler.removeCallbacksAndMessages(null);
        AvpPlayer closing = player;
        player = null;
        prepared =
                started =
                        playing =
                                completed = scrubbing = seeking = keyboardScrub = videoOnly = false;
        refreshControls();
        if (closing != null) closing.release();
    }

    private void resizeSurface(int width, int height) {
        if (width <= 0 || height <= 0 || root.getWidth() <= 0 || root.getHeight() <= 0) return;
        double scale =
                Math.min((double) root.getWidth() / width, (double) root.getHeight() / height);
        FrameLayout.LayoutParams layout = (FrameLayout.LayoutParams) surfaceView.getLayoutParams();
        layout.width = (int) (width * scale);
        layout.height = (int) (height * scale);
        surfaceView.setLayoutParams(layout);
    }

    private static String formatTime(int ms) {
        int seconds = Math.max(0, ms) / 1_000;
        return seconds >= 3600
                ? String.format(
                        Locale.ROOT,
                        "%d:%02d:%02d",
                        seconds / 3600,
                        seconds / 60 % 60,
                        seconds % 60)
                : String.format(Locale.ROOT, "%02d:%02d", seconds / 60, seconds % 60);
    }
}
