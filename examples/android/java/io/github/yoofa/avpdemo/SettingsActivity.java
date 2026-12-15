package io.github.yoofa.avpdemo;

import android.os.Bundle;
import android.widget.TextView;

import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;

import io.github.yoofa.avp.AvpPlayer;

import java.util.function.Consumer;
import java.util.function.IntConsumer;
import java.util.function.IntSupplier;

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
        bindChoice(
                R.id.audioOutput,
                R.id.audioOutputSummary,
                R.string.audio_output,
                policies,
                labels,
                settings::passthrough,
                settings::setPassthrough);
        bindChoice(
                R.id.tunnelPlayback,
                R.id.tunnelPlaybackSummary,
                R.string.tunnel_playback,
                new int[] {
                    AvpPlayer.TUNNEL_PLAYBACK_OFF,
                    AvpPlayer.TUNNEL_PLAYBACK_AUTO,
                    AvpPlayer.TUNNEL_PLAYBACK_PREFER,
                    AvpPlayer.TUNNEL_PLAYBACK_FORCE
                },
                new String[] {
                    getString(R.string.tunnel_off),
                    getString(R.string.tunnel_auto),
                    getString(R.string.tunnel_prefer),
                    getString(R.string.tunnel_force)
                },
                settings::tunnelPlayback,
                settings::setTunnelPlayback);

        bindSwitch(
                R.id.aacOffloadAdts,
                settings.aacOffloadAdtsEnabled(),
                settings::setAacOffloadAdtsEnabled);
        bindSwitch(R.id.audioOnly, settings.audioOnly(), settings::setAudioOnly);
        bindSwitch(R.id.mediaOnly, settings.mediaOnly(), settings::setMediaOnly);
        bindSwitch(R.id.seekLogs, settings.seekLogsEnabled(), settings::setSeekLogsEnabled);
    }

    private void bindChoice(
            int rowId,
            int summaryId,
            int title,
            int[] values,
            String[] labels,
            IntSupplier read,
            IntConsumer update) {
        TextView summary = findViewById(summaryId);
        summary.setText(labels[policyIndex(values, read.getAsInt())]);
        findViewById(rowId)
                .setOnClickListener(
                        v ->
                                new MaterialAlertDialogBuilder(this)
                                        .setTitle(title)
                                        .setSingleChoiceItems(
                                                labels,
                                                policyIndex(values, read.getAsInt()),
                                                (dialog, index) -> {
                                                    update.accept(values[index]);
                                                    summary.setText(labels[index]);
                                                    dialog.dismiss();
                                                })
                                        .setNegativeButton(android.R.string.cancel, null)
                                        .show());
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
