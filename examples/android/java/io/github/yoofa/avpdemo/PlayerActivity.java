package io.github.yoofa.avpdemo;

import android.app.Dialog;
import android.content.ActivityNotFoundException;
import android.content.pm.PackageManager;
import android.content.res.AssetFileDescriptor;
import android.content.res.Configuration;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.util.Log;
import android.util.Pair;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityManager;
import android.widget.CheckedTextView;
import android.widget.FrameLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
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
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/** Fullscreen AVP player with touch and directional controls. */
public class PlayerActivity extends AppCompatActivity {
    public static final String EXTRA_FILE_PATH = "file_path";
    public static final String EXTRA_AUDIO_ONLY = "audio_only";

    private static final String TAG = "PlayerActivity";
    private static final float[] PLAYBACK_RATES = {0.5f, 0.75f, 1f, 1.25f, 1.5f, 2f};
    private static final int SKIP_MS = 10_000;
    private static final int AUTO_SUBTITLE_TRACK = -2;
    private static final long CONTROL_HIDE_DELAY_MS = 5_000;
    private static final long POSITION_UPDATE_INTERVAL_MS = 500;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ActivityResultLauncher<String[]> subtitlePicker =
            registerForActivityResult(
                    new ActivityResultContracts.OpenMultipleDocuments(), this::onSubtitlesPicked);
    private FrameLayout root;
    private SurfaceView surfaceView;
    private View controls;
    private TextView title;
    private TextView status;
    private TextView position;
    private TextView duration;
    private TextView statsPosition;
    private MaterialButton playPause;
    private MaterialButton lockButton;
    private SeekBar timeline;

    // Player ownership and UI state are confined to the main thread.
    private AvpPlayer player;
    private Pair<Uri, Uri> pendingSubtitle;
    private int pendingSubtitleTrack = -1;
    private final Map<Pair<Uri, Uri>, Integer> externalSubtitles = new LinkedHashMap<>();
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
    private boolean television;
    private boolean controlsLocked;
    private boolean exitOnBack;
    private float playbackRate = 1f;
    private int restorePosition;
    private int videoTrack = -1;
    private int audioTrack = -1;
    private int subtitleTrack = AUTO_SUBTITLE_TRACK;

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
            subtitleTrack = savedInstanceState.getInt("subtitle_track", AUTO_SUBTITLE_TRACK);
            controlsLocked = savedInstanceState.getBoolean("controls_locked");
        }
        getWindow()
                .addFlags(
                        WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                                | WindowManager.LayoutParams.FLAG_FULLSCREEN);
        setContentView(R.layout.activity_player);
        root = findViewById(R.id.playerRoot);
        surfaceView = findViewById(R.id.surfaceView);
        surfaceView.addOnLayoutChangeListener(
                (view, l, t, r, b, ol, ot, or, ob) -> updateSubtitleViewport());
        controls = findViewById(R.id.controlsOverlay);
        title = findViewById(R.id.tvTitle);
        status = findViewById(R.id.playerStatus);
        position = findViewById(R.id.tvPosition);
        duration = findViewById(R.id.tvDuration);
        statsPosition = findViewById(R.id.playerStatsPosition);
        playPause = findViewById(R.id.btnPlayPause);
        timeline = findViewById(R.id.seekBar);
        television =
                (getResources().getConfiguration().uiMode & Configuration.UI_MODE_TYPE_MASK)
                        == Configuration.UI_MODE_TYPE_TELEVISION;
        View back = findViewById(R.id.btnBack);
        back.setVisibility(television ? View.GONE : View.VISIBLE);
        if (!television
                && getPackageManager().hasSystemFeature(PackageManager.FEATURE_TOUCHSCREEN)) {
            lockButton = findViewById(R.id.btnPlayerLock);
            lockButton.setOnClickListener(
                    v -> {
                        controlsLocked = !controlsLocked;
                        setControlsVisible(true);
                    });
        }
        back.setOnClickListener(v -> finish());
        getOnBackPressedDispatcher()
                .addCallback(
                        this,
                        new OnBackPressedCallback(true) {
                            @Override
                            public void handleOnBackPressed() {
                                if (controlsLocked) return;
                                if (!television || !prepared || exitOnBack) {
                                    finish();
                                } else if (controlsVisible()) {
                                    setControlsVisible(false);
                                } else {
                                    setControlsVisible(true);
                                    exitOnBack = true;
                                    playPause.requestFocus();
                                }
                            }
                        });

        Uri uri = getIntent().getData();
        String path = getIntent().getStringExtra(EXTRA_FILE_PATH);
        if (uri == null && (path == null || path.isEmpty())) {
            showError("No media source");
            return;
        }
        title.setText(mediaTitle(uri, path));
        settings = new PlaybackSettings(this);
        audioOnly = getIntent().getBooleanExtra(EXTRA_AUDIO_ONLY, false) || settings.audioOnly();
        setupControls();
        setControlsVisible(!controlsLocked);
        root.addOnLayoutChangeListener(
                (view, l, t, r, b, oldL, oldT, oldR, oldB) -> {
                    updateSubtitleViewport();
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
                                    rememberPickedSubtitle();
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

    private void updateSubtitleViewport() {
        if (player == null || root.getWidth() <= 0 || root.getHeight() <= 0) return;
        boolean hasVideoRect =
                surfaceView.getVisibility() == View.VISIBLE
                        && surfaceView.getWidth() > 0
                        && surfaceView.getHeight() > 0;
        int left = hasVideoRect ? surfaceView.getLeft() : 0;
        int top = hasVideoRect ? surfaceView.getTop() : 0;
        int right = hasVideoRect ? surfaceView.getRight() : root.getWidth();
        int bottom = hasVideoRect ? surfaceView.getBottom() : root.getHeight();
        player.setSubtitleViewport(root.getWidth(), root.getHeight(), left, top, right, bottom);
    }

    private void open(Uri uri, String path, Surface surface) {
        status.setText(R.string.preparing);
        findViewById(R.id.playerLoading).setVisibility(View.VISIBLE);
        findViewById(R.id.playerStatusPanel).setVisibility(View.VISIBLE);
        try {
            AvpPlayer.Builder builder =
                    new AvpPlayer.Builder(this).setHttpProvider(new OkHttpHttpProvider(this));
            List<String> subtitleLanguages = new ArrayList<>();
            android.os.LocaleList locales = getResources().getConfiguration().getLocales();
            for (int i = 0; i < locales.size(); i++) {
                Locale locale = locales.get(i);
                subtitleLanguages.add(locale.toLanguageTag());
                try {
                    subtitleLanguages.add(locale.getISO3Language());
                } catch (java.util.MissingResourceException ignored) {
                    // The BCP 47 tag is still usable.
                }
            }
            builder.setPreferredSubtitleLanguages(subtitleLanguages.toArray(new String[0]));
            builder.setAudioPassthroughPolicy(settings.passthrough())
                    .setAacOffloadAdtsEnabled(settings.aacOffloadAdtsEnabled())
                    .setTunnelPlaybackConfig(settings.tunnelPlayback())
                    .setAudioOnly(audioOnly);
            AvpPlayer opening = builder.build();
            player = opening;
            pendingSubtitleTrack = -1;
            opening.setSubtitleTrackListener(
                    new AvpPlayer.SubtitleTrackListener() {
                        @Override
                        public void onTracksChanged() {
                            if (player != opening) return;
                            selectPickedSubtitle();
                            updateTrackButtons();
                            updateStatsPanel();
                        }

                        @Override
                        public void onSubtitleError(int id, int status) {
                            if (player != opening) return;
                            if (pendingSubtitleTrack == id) pendingSubtitleTrack = -1;
                            showSubtitleError("Could not load subtitle (" + status + ")");
                        }
                    });
            opening.setSubtitleOutput(
                    (io.github.yoofa.avp.SubtitleView) findViewById(R.id.subtitleView));
            updateSubtitleViewport();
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
                                        restoreSubtitleSelection();
                                        videoOnly = !audioOnly && isVideoOnly(p);
                                        if (videoOnly) p.setPlaybackRate(playbackRate);
                                        findViewById(R.id.playerStatusPanel)
                                                .setVisibility(View.GONE);
                                        int length = p.getDuration();
                                        timeline.setMax(Math.max(0, length));
                                        updateTrackButtons();
                                        timeline.setKeyProgressIncrement(
                                                Math.max(1, Math.min(SKIP_MS, length / 20)));
                                        duration.setText(
                                                length > 0
                                                        ? formatTime(length)
                                                        : getString(R.string.unknown_duration));
                                        if (restorePosition > 0 && length > 0)
                                            seekTo(restorePosition);
                                        restorePosition = 0;
                                        restorePickedSubtitles();
                                        updatePlaying();
                                        refreshControls();
                                        updateStatsPanel();
                                        if (!root.isInTouchMode()) {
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
                                        if (!controlsLocked) setControlsVisible(true);
                                    }));
            opening.setOnSeekCompleteListener(
                    p ->
                            onCurrentPlayer(
                                    p,
                                    () -> {
                                        seeking = false;
                                        selectPickedSubtitle();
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
        playPause.setOnClickListener(v -> togglePlayback());
        findViewById(R.id.btnRewind).setOnClickListener(v -> skip(-SKIP_MS));
        findViewById(R.id.btnForward).setOnClickListener(v -> skip(SKIP_MS));
        findViewById(R.id.btnVideoTrack)
                .setOnClickListener(v -> showTracks(TrackInfo.MEDIA_TRACK_TYPE_VIDEO));
        findViewById(R.id.btnAudioTrack)
                .setOnClickListener(v -> showTracks(TrackInfo.MEDIA_TRACK_TYPE_AUDIO));
        findViewById(R.id.btnSubtitleTrack)
                .setOnClickListener(v -> showTracks(TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE));
        findViewById(R.id.btnSpeed).setOnClickListener(v -> showPlaybackSpeed());
        findViewById(R.id.btnPlayerSettings).setOnClickListener(this::showPlayerSettings);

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

    private void showPlayerSettings(View anchor) {
        if (!prepared) return;
        handler.removeCallbacks(hideControls);
        Dialog panel = new Dialog(this, R.style.AvpPlayerSettingsDialog);
        panel.setContentView(R.layout.player_settings_panel);
        panel.setCanceledOnTouchOutside(true);

        CheckedTextView repeat = panel.findViewById(R.id.repeatPlayback);
        repeat.setChecked(settings.repeatPlayback());
        repeat.setOnClickListener(
                view -> {
                    repeat.toggle();
                    settings.setRepeatPlayback(repeat.isChecked());
                    if (prepared) player.setLooping(repeat.isChecked() && playing);
                });
        CheckedTextView stats = panel.findViewById(R.id.playbackStats);
        stats.setChecked(settings.statsEnabled());
        stats.setOnClickListener(
                view -> {
                    stats.toggle();
                    settings.setStatsEnabled(stats.isChecked());
                    updateStatsPanel();
                });
        panel.setOnDismissListener(
                dialog -> {
                    controls.setAlpha(1f);
                    if (television && controlsVisible()) anchor.requestFocus();
                    scheduleHide();
                });

        Window window = panel.getWindow();
        window.addFlags(
                WindowManager.LayoutParams.FLAG_FULLSCREEN
                        | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        window.getDecorView()
                .setSystemUiVisibility(getWindow().getDecorView().getSystemUiVisibility());
        int inset = getResources().getDimensionPixelSize(R.dimen.player_settings_inset);
        WindowManager.LayoutParams bounds = window.getAttributes();
        bounds.gravity = Gravity.RIGHT | Gravity.CENTER_VERTICAL;
        bounds.x = inset;
        bounds.width =
                Math.min(
                        root.getWidth() - 2 * inset,
                        getResources().getDimensionPixelSize(R.dimen.player_settings_width));
        bounds.height = root.getHeight() - 2 * inset;
        window.setAttributes(bounds);
        if (television) repeat.requestFocus();
        controls.setAlpha(0f);
        panel.show();
    }

    private void updateStatsPanel() {
        boolean visible = prepared && settings.statsEnabled();
        findViewById(R.id.playerStats).setVisibility(visible ? View.VISIBLE : View.GONE);
        if (!visible) return;

        StringBuilder details = new StringBuilder();
        for (int index = 0, count = player.getTrackCount(); index < count; index++) {
            TrackInfo track = player.getTrackInfo(index);
            if (track == null || !track.isSelected()) continue;
            int type = track.getTrackType();
            if (type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO && audioOnly) continue;
            details.append(trackTypeLabel(type))
                    .append(": ")
                    .append(trackLabel(track))
                    .append('\n');
        }
        TextView tracks = findViewById(R.id.playerStatsTracks);
        tracks.setText(details.toString().trim());
        tracks.setVisibility(details.length() > 0 ? View.VISIBLE : View.GONE);
        updateStatsPosition();
    }

    private void updateStatsPosition() {
        if (!prepared || !statsPosition.isShown()) return;
        int state =
                completed
                        ? R.string.stats_completed
                        : seeking
                                ? R.string.stats_seeking
                                : playing ? R.string.stats_playing : R.string.stats_paused;
        String text =
                getString(R.string.stats_position, position.getText(), duration.getText())
                        + '\n'
                        + getString(
                                R.string.stats_status,
                                getString(state),
                                formatRate(player.getPlaybackRate()));
        int width = audioOnly ? 0 : player.getVideoWidth();
        int height = audioOnly ? 0 : player.getVideoHeight();
        if (width > 0 && height > 0) {
            text += '\n' + getString(R.string.stats_resolution, width, height);
        }
        if (!text.contentEquals(statsPosition.getText())) statsPosition.setText(text);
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

    private void addSubtitle() {
        try {
            // Subtitle extensions such as .sup and .srt may be reported as octet-stream.
            subtitlePicker.launch(new String[] {"*/*"});
        } catch (ActivityNotFoundException e) {
            showSubtitleError("No system file picker is available");
        }
    }

    private void onSubtitlesPicked(List<Uri> uris) {
        if (uris.isEmpty()) return;
        Uri index = null;
        Uri companion = null;
        for (Uri uri : uris) {
            String name = mediaTitle(uri, null);
            if (name == null) continue;
            String lower = name.toLowerCase(Locale.ROOT);
            if (lower.endsWith(".idx")) index = uri;
            if (lower.endsWith(".sub")) companion = uri;
        }
        if (uris.size() == 2 && index != null && companion != null) {
            pendingSubtitle = Pair.create(index, companion);
        } else if (uris.size() == 1 && index == null && companion == null) {
            pendingSubtitle = Pair.create(uris.get(0), null);
        } else {
            showSubtitleError("Select one subtitle, or select both the .idx and .sub files");
            return;
        }
        addPickedSubtitle();
    }

    private void addPickedSubtitle() {
        if (pendingSubtitle == null || player == null || !prepared) return;
        Pair<Uri, Uri> uri = pendingSubtitle;
        pendingSubtitle = null;
        Integer existing = externalSubtitles.get(uri);
        pendingSubtitleTrack = existing != null ? existing : openSubtitle(uri);
        selectPickedSubtitle();
    }

    private int openSubtitle(Pair<Uri, Uri> document) {
        String name = mediaTitle(document.first, null);
        try (AssetFileDescriptor file =
                        getContentResolver().openAssetFileDescriptor(document.first, "r");
                AssetFileDescriptor companion =
                        document.second == null
                                ? null
                                : getContentResolver()
                                        .openAssetFileDescriptor(document.second, "r")) {
            if (file == null || (document.second != null && companion == null)) {
                throw new IOException("No file descriptor for subtitle");
            }
            int id = player.addSubtitleSource(name == null ? "Subtitle" : name, file, companion);
            if (id < 0) {
                showSubtitleError("Could not load subtitle (" + id + ")");
                return -1;
            }
            externalSubtitles.put(document, id);
            return id;
        } catch (IOException | SecurityException e) {
            Log.w(TAG, "Could not open subtitle", e);
            showSubtitleError("Could not open subtitle file");
            return -1;
        }
    }

    private void rememberPickedSubtitle() {
        if (player == null || pendingSubtitle != null || externalSubtitles.isEmpty()) return;
        int selected = pendingSubtitleTrack;
        if (selected < 0) {
            for (TrackInfo track : getTracks(TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE)) {
                if (track.isSelected()) {
                    selected = track.getTrackIndex();
                    break;
                }
            }
        }
        for (Map.Entry<Pair<Uri, Uri>, Integer> entry : externalSubtitles.entrySet()) {
            if (entry.getValue() == selected) {
                pendingSubtitle = entry.getKey();
                return;
            }
        }
    }

    private void restorePickedSubtitles() {
        List<Pair<Uri, Uri>> sources = new ArrayList<>(externalSubtitles.keySet());
        externalSubtitles.clear();
        for (Pair<Uri, Uri> uri : sources) {
            if (!uri.equals(pendingSubtitle)) openSubtitle(uri);
        }
        addPickedSubtitle();
    }

    private void restoreSubtitleSelection() {
        if (subtitleTrack == AUTO_SUBTITLE_TRACK) return;
        if (subtitleTrack >= 0) {
            if (!player.trySelectTrack(subtitleTrack, true)) subtitleTrack = AUTO_SUBTITLE_TRACK;
            return;
        }
        for (TrackInfo track : getTracks(TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE)) {
            if (track.isSelected()) {
                player.trySelectTrack(track.getTrackIndex(), false);
                break;
            }
        }
    }

    private void selectPickedSubtitle() {
        if (pendingSubtitleTrack < 0 || seeking || !prepared) return;
        for (TrackInfo track : getTracks(TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE)) {
            if (track.getTrackIndex() != pendingSubtitleTrack) continue;
            pendingSubtitleTrack = -1;
            if (player.trySelectTrack(track.getTrackIndex(), true)) {
                subtitleTrack = AUTO_SUBTITLE_TRACK;
            } else {
                showSubtitleError("Could not select subtitle");
            }
            return;
        }
    }

    private void showSubtitleError(String message) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
    }

    private void showTracks(int type) {
        if (!prepared) return;
        List<TrackInfo> tracks = getTracks(type);
        if (tracks.size() < 2 && type != TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE) return;
        String title =
                type == TrackInfo.MEDIA_TRACK_TYPE_VIDEO
                        ? "Video"
                        : type == TrackInfo.MEDIA_TRACK_TYPE_AUDIO ? "Audio" : "Subtitles";
        MaterialAlertDialogBuilder dialog =
                new MaterialAlertDialogBuilder(this)
                        .setTitle(title)
                        .setNegativeButton("Close", null);
        if (type == TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE) {
            String[] labels = new String[tracks.size() + 1];
            labels[0] = "Off";
            int selected = 0;
            for (int i = 0; i < tracks.size(); i++) {
                labels[i + 1] = trackLabel(tracks.get(i));
                if (tracks.get(i).isSelected()) selected = i + 1;
            }
            dialog.setNeutralButton("Add subtitle", (window, which) -> addSubtitle());
            if (selected > 0
                    && externalSubtitles.containsValue(tracks.get(selected - 1).getTrackIndex())) {
                int id = tracks.get(selected - 1).getTrackIndex();
                dialog.setPositiveButton(
                        "Remove",
                        (window, which) -> {
                            player.removeSubtitleSource(id);
                            externalSubtitles.values().remove(id);
                        });
            }
            final int current = selected;
            dialog.setSingleChoiceItems(
                    labels,
                    selected,
                    (window, choice) -> {
                        pendingSubtitleTrack = -1;
                        if (choice != current) {
                            int id =
                                    tracks.get((choice == 0 ? current : choice) - 1)
                                            .getTrackIndex();
                            if (player.trySelectTrack(id, choice != 0)) {
                                subtitleTrack =
                                        choice == 0
                                                ? -1
                                                : externalSubtitles.containsValue(id)
                                                        ? AUTO_SUBTITLE_TRACK
                                                        : id;
                            } else {
                                showSubtitleError("Subtitle track unavailable");
                            }
                        } else if (choice == 0) {
                            subtitleTrack = -1;
                        }
                        window.dismiss();
                    });
        } else if (timeline.getMax() == 0) {
            StringBuilder details = new StringBuilder();
            for (TrackInfo track : tracks) details.append(trackLabel(track)).append('\n');
            details.append("\nTrack selection requires a seekable source.");
            dialog.setMessage(details.toString().trim());
        } else {
            String[] labels = new String[tracks.size()];
            int selected = -1;
            for (int i = 0; i < tracks.size(); i++) {
                labels[i] = trackLabel(tracks.get(i));
                if (tracks.get(i).isSelected()) selected = i;
            }
            dialog.setSingleChoiceItems(
                    labels,
                    selected,
                    (window, choice) -> {
                        window.dismiss();
                        TrackInfo track = tracks.get(choice);
                        if (!track.isSelected()) selectTrack(type, track.getTrackIndex());
                    });
        }
        dialog.show();
    }

    private void updateTrackButtons() {
        boolean video = !audioOnly && getTracks(TrackInfo.MEDIA_TRACK_TYPE_VIDEO).size() > 1;
        boolean audio = getTracks(TrackInfo.MEDIA_TRACK_TYPE_AUDIO).size() > 1;
        boolean subtitles = prepared && !audioOnly;
        findViewById(R.id.btnVideoTrack).setVisibility(video ? View.VISIBLE : View.GONE);
        findViewById(R.id.btnAudioTrack).setVisibility(audio ? View.VISIBLE : View.GONE);
        findViewById(R.id.btnSubtitleTrack).setVisibility(subtitles ? View.VISIBLE : View.GONE);
        int firstControl = R.id.btnSpeed;
        if (subtitles) firstControl = R.id.btnSubtitleTrack;
        if (audio) firstControl = R.id.btnAudioTrack;
        if (video) firstControl = R.id.btnVideoTrack;
        timeline.setNextFocusDownId(firstControl);
    }

    private List<TrackInfo> getTracks(int type) {
        List<TrackInfo> tracks = new ArrayList<>();
        for (int index = 0, count = player.getTrackCount(); index < count; index++) {
            TrackInfo track = player.getTrackInfo(index);
            if (track != null && matchesTrackType(track, type)) tracks.add(track);
        }
        return tracks;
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

    private static boolean matchesTrackType(TrackInfo track, int type) {
        return track.getTrackType() == type
                || (type == TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE
                        && track.getTrackType() == TrackInfo.MEDIA_TRACK_TYPE_TIMED_TEXT);
    }

    private static String trackTypeLabel(int type) {
        switch (type) {
            case TrackInfo.MEDIA_TRACK_TYPE_VIDEO:
                return "Video";
            case TrackInfo.MEDIA_TRACK_TYPE_AUDIO:
                return "Audio";
            case TrackInfo.MEDIA_TRACK_TYPE_SUBTITLE:
            case TrackInfo.MEDIA_TRACK_TYPE_TIMED_TEXT:
                return "Subtitles";
            default:
                return "Media";
        }
    }

    private static String trackLabel(TrackInfo track) {
        List<String> parts = new ArrayList<>();
        String title = track.getTitle();
        if (title == null || title.trim().isEmpty()) {
            String handler = track.getHandlerName();
            if (handler != null && !TrackHandlerNames.isGeneric(handler)) {
                title = handler;
            }
        }
        if (title != null && !title.trim().isEmpty()) parts.add(title.trim());
        String language = track.getLanguage();
        if (language != null
                && !language.isEmpty()
                && !language.equalsIgnoreCase("und")
                && !language.equalsIgnoreCase("zxx")) {
            java.util.Locale locale = java.util.Locale.forLanguageTag(language);
            String display = locale.getDisplayName();
            parts.add(display.isEmpty() ? language : display);
        }
        String mime = track.getMimeType();
        if (mime != null && !mime.isEmpty()) {
            switch (mime) {
                case "video/avc":
                    parts.add("H.264");
                    break;
                case "video/hevc":
                    parts.add("HEVC");
                    break;
                case "video/dolby-vision":
                    parts.add("Dolby Vision");
                    break;
                case "video/av01":
                    parts.add("AV1");
                    break;
                case "video/x-vnd.on2.vp9":
                    parts.add("VP9");
                    break;
                case "audio/mp4a-latm":
                    parts.add("AAC");
                    break;
                case "audio/ac3":
                    parts.add("Dolby Digital (AC-3)");
                    break;
                case "audio/eac3":
                    parts.add("Dolby Digital Plus (E-AC-3)");
                    break;
                default:
                    parts.add(mime);
                    break;
            }
        } else if (track.getCodecTag() != null && !track.getCodecTag().isEmpty()) {
            parts.add(track.getCodecTag());
        }
        MediaFormat format = track.getFormat();
        if (format != null && format.getWidth() > 0 && format.getHeight() > 0) {
            parts.add(format.getWidth() + " × " + format.getHeight());
        }
        if (track.getFrameRate() > 0) {
            java.text.NumberFormat rate = java.text.NumberFormat.getNumberInstance();
            rate.setMaximumFractionDigits(3);
            parts.add(rate.format(track.getFrameRate()) + " fps");
        }
        if (track.getChannelCount() > 0) {
            parts.add(
                    track.getChannelCount() == 1
                            ? "Mono"
                            : track.getChannelCount() == 2
                                    ? "Stereo"
                                    : track.getChannelCount() + " channels");
        }
        if (format != null && format.getSampleRate() > 0) parts.add(format.getSampleRate() + " Hz");
        if (track.getBitrate() > 0) parts.add(Math.round(track.getBitrate() / 1000.0) + " kb/s");
        int disposition = track.getDisposition();
        if ((disposition & TrackInfo.DISPOSITION_DEFAULT) != 0) parts.add("Default");
        if ((disposition & TrackInfo.DISPOSITION_FORCED) != 0) parts.add("Forced");
        if ((disposition & TrackInfo.DISPOSITION_COMMENTARY) != 0) parts.add("Commentary");
        if ((disposition & TrackInfo.DISPOSITION_HEARING_IMPAIRED) != 0)
            parts.add("Hearing impaired");
        if ((disposition & TrackInfo.DISPOSITION_VISUAL_IMPAIRED) != 0)
            parts.add("Audio description");
        return parts.isEmpty() ? trackTypeLabel(track.getTrackType()) : String.join(" · ", parts);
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
            player.setLooping(settings.repeatPlayback() && playing);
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
                    updateStatsPosition();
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
        int visibility = prepared ? View.VISIBLE : View.GONE;
        findViewById(R.id.playerTransport).setVisibility(visibility);
        findViewById(R.id.playerDock).setVisibility(visibility);
        timeline.setEnabled(seekable);
        timeline.setFocusable(seekable);
        findViewById(R.id.btnRewind).setEnabled(seekable);
        findViewById(R.id.btnForward).setEnabled(seekable);
        TextView speed = findViewById(R.id.btnSpeed);
        speed.setEnabled(prepared);
        speed.setText(formatRate(videoOnly ? playbackRate : 1f));
        speed.setContentDescription(getString(R.string.playback_speed_value, speed.getText()));
        playPause.setEnabled(prepared);
        playPause.setIconResource(
                playing
                        ? R.drawable.ic_pause
                        : completed ? R.drawable.ic_replay : R.drawable.ic_play);
        playPause.setContentDescription(
                getString(playing ? R.string.pause : completed ? R.string.replay : R.string.play));
        if (!controlsLocked) updateLockButton(controlsVisible());
    }

    private boolean controlsVisible() {
        return controls.getVisibility() == View.VISIBLE;
    }

    private void setControlsVisible(boolean visible) {
        exitOnBack = false;
        controls.setVisibility(visible && !controlsLocked ? View.VISIBLE : View.GONE);
        updateLockButton(visible);
        scheduleHide();
    }

    private void updateLockButton(boolean visible) {
        if (lockButton == null) return;
        lockButton.setVisibility(
                visible && (controlsLocked || prepared) ? View.VISIBLE : View.GONE);
        lockButton.setIconResource(controlsLocked ? R.drawable.ic_lock : R.drawable.ic_lock_open);
        lockButton.setContentDescription(
                getString(controlsLocked ? R.string.unlock_controls : R.string.lock_controls));
    }

    private void scheduleHide() {
        handler.removeCallbacks(hideControls);
        boolean autoHide =
                controlsLocked
                        ? lockButton != null && lockButton.getVisibility() == View.VISIBLE
                        : playing && controlsVisible() && !scrubbing && !keyboardScrub && !seeking;
        if (autoHide
                && hasWindowFocus()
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
            if (!controlsLocked
                    && event.getAction() == KeyEvent.ACTION_UP
                    && (key == KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE
                            || (key == KeyEvent.KEYCODE_MEDIA_PLAY && !playing)
                            || (key == KeyEvent.KEYCODE_MEDIA_PAUSE && playing))) {
                togglePlayback();
            }
            return true;
        }
        if (key == KeyEvent.KEYCODE_MEDIA_REWIND || key == KeyEvent.KEYCODE_MEDIA_FAST_FORWARD) {
            if (!controlsLocked && event.getAction() == KeyEvent.ACTION_DOWN) {
                skip(key == KeyEvent.KEYCODE_MEDIA_REWIND ? -SKIP_MS : SKIP_MS);
            }
            return true;
        }
        boolean activate = key == KeyEvent.KEYCODE_DPAD_CENTER || key == KeyEvent.KEYCODE_ENTER;
        boolean directional = key >= KeyEvent.KEYCODE_DPAD_UP && key <= KeyEvent.KEYCODE_DPAD_RIGHT;
        if (activate || directional) {
            if (controlsLocked) return true;
            exitOnBack = false;
        }
        if ((activate || directional) && !controlsVisible()) {
            if (event.getAction() == KeyEvent.ACTION_UP) {
                if (activate) {
                    togglePlayback();
                } else if (key == KeyEvent.KEYCODE_DPAD_LEFT
                        || key == KeyEvent.KEYCODE_DPAD_RIGHT) {
                    skip(key == KeyEvent.KEYCODE_DPAD_LEFT ? -SKIP_MS : SKIP_MS);
                } else {
                    setControlsVisible(true);
                }
                playPause.requestFocus();
            }
            return true;
        }
        if (activate || directional) scheduleHide();
        return super.dispatchKeyEvent(event);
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
        updateStatsPanel();
    }

    @Override
    protected void onPause() {
        exitOnBack = false;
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
        state.putInt("subtitle_track", subtitleTrack);
        state.putBoolean("controls_locked", controlsLocked);
    }

    @Override
    protected void onDestroy() {
        releasePlayer();
        super.onDestroy();
    }

    private void showError(String message) {
        releasePlayer();
        controlsLocked = false;
        status.setText(message);
        findViewById(R.id.playerLoading).setVisibility(View.GONE);
        findViewById(R.id.playerStatusPanel).setVisibility(View.VISIBLE);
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
        updateStatsPanel();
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
