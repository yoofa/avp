package io.github.yoofa.avpdemo;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.widget.LinearLayout;
import android.widget.Switch;

import io.github.yoofa.avp.AvpPlayer;

final class PlaybackSettings {
    private static final String PASSTHROUGH = "audio_passthrough";
    private static final String AUDIO_ONLY = "audio_only";
    private static final String MEDIA_ONLY = "media_only";
    private static final String SEEK_LOGS = "seek_logs";

    private final Context context;
    private final SharedPreferences preferences;

    PlaybackSettings(Context context) {
        this.context = context;
        preferences = context.getSharedPreferences("playback", Context.MODE_PRIVATE);
    }

    boolean audioOnly() {
        return preferences.getBoolean(AUDIO_ONLY, false);
    }

    int passthrough() {
        return preferences.getInt(PASSTHROUGH, AvpPlayer.PASSTHROUGH_AUTO);
    }

    boolean mediaOnly() {
        return preferences.getBoolean(MEDIA_ONLY, true);
    }

    boolean seekLogsEnabled() {
        return preferences.getBoolean(SEEK_LOGS, false);
    }

    void show(Runnable onMediaFilterChanged) {
        boolean previousMediaOnly = mediaOnly();
        String[] policies = {"Always PCM", "Prefer passthrough", "Auto (Dolby / DTS)"};
        LinearLayout options = new LinearLayout(context);
        options.setOrientation(LinearLayout.VERTICAL);
        int padding = Math.round(24 * context.getResources().getDisplayMetrics().density);
        options.setPadding(padding, padding / 2, padding, 0);
        addSwitch(options, "Audio only", AUDIO_ONLY, audioOnly(), padding * 2);
        addSwitch(options, "Media only", MEDIA_ONLY, previousMediaOnly, padding * 2);
        addSwitch(options, "Detailed seek logs", SEEK_LOGS, seekLogsEnabled(), padding * 2);
        new AlertDialog.Builder(context)
                .setTitle("Settings")
                .setSingleChoiceItems(
                        policies,
                        passthrough(),
                        (dialog, choice) -> preferences.edit().putInt(PASSTHROUGH, choice).apply())
                .setView(options)
                .setOnDismissListener(
                        dialog -> {
                            if (previousMediaOnly != mediaOnly()) onMediaFilterChanged.run();
                        })
                .setPositiveButton("Done", null)
                .show();
    }

    private void addSwitch(
            LinearLayout options, String label, String key, boolean checked, int minHeight) {
        Switch toggle = new Switch(context);
        toggle.setText(label);
        toggle.setMinHeight(minHeight);
        toggle.setBackgroundResource(R.drawable.control_focus);
        toggle.setChecked(checked);
        toggle.setOnCheckedChangeListener(
                (button, enabled) -> preferences.edit().putBoolean(key, enabled).apply());
        options.addView(toggle);
    }
}
