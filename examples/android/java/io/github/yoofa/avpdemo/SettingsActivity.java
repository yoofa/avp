package io.github.yoofa.avpdemo;

import android.os.Bundle;
import android.widget.TextView;

import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;

import io.github.yoofa.avp.AvpPlayer;

import java.util.function.Consumer;

/** Playback, browsing, and diagnostic preferences. */
public class SettingsActivity extends AppCompatActivity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_settings);

        MaterialToolbar toolbar = findViewById(R.id.settingsToolbar);
        toolbar.setNavigationOnClickListener(v -> finish());

        PlaybackSettings settings = new PlaybackSettings(this);
        int[] policies = {
            AvpPlayer.PASSTHROUGH_AUTO,
            AvpPlayer.PASSTHROUGH_ALWAYS_PCM,
            AvpPlayer.PASSTHROUGH_PREFER_PASSTHROUGH
        };
        String[] labels = {
            getString(R.string.output_auto),
            getString(R.string.output_pcm),
            getString(R.string.output_passthrough)
        };
        TextView summary = findViewById(R.id.audioOutputSummary);
        summary.setText(labels[policyIndex(policies, settings.passthrough())]);
        findViewById(R.id.audioOutput)
                .setOnClickListener(
                        v ->
                                new MaterialAlertDialogBuilder(this)
                                        .setTitle(R.string.audio_output)
                                        .setSingleChoiceItems(
                                                labels,
                                                policyIndex(policies, settings.passthrough()),
                                                (dialog, index) -> {
                                                    settings.setPassthrough(policies[index]);
                                                    summary.setText(labels[index]);
                                                    dialog.dismiss();
                                                })
                                        .setNegativeButton(android.R.string.cancel, null)
                                        .show());

        bindSwitch(R.id.audioOnly, settings.audioOnly(), settings::setAudioOnly);
        bindSwitch(R.id.mediaOnly, settings.mediaOnly(), settings::setMediaOnly);
        bindSwitch(R.id.seekLogs, settings.seekLogsEnabled(), settings::setSeekLogsEnabled);
    }

    private void bindSwitch(int id, boolean checked, Consumer<Boolean> update) {
        MaterialSwitch toggle = findViewById(id);
        toggle.setChecked(checked);
        toggle.setOnCheckedChangeListener((v, enabled) -> update.accept(enabled));
    }

    private static int policyIndex(int[] policies, int policy) {
        for (int i = 0; i < policies.length; i++) {
            if (policies[i] == policy) return i;
        }
        return 0;
    }
}
