package io.github.yoofa.avpdemo;

import android.content.Context;
import android.content.SharedPreferences;

import io.github.yoofa.avp.AvpPlayer;

final class PlaybackSettings {
    private static final String PASSTHROUGH = "audio_passthrough";
    private static final String AUDIO_ONLY = "audio_only";
    private static final String MEDIA_ONLY = "media_only";
    private static final String SEEK_LOGS = "seek_logs";
    private static final String REPEAT_PLAYBACK = "repeat_playback";
    private static final String STATS_ENABLED = "stats_enabled";

    private final SharedPreferences preferences;

    PlaybackSettings(Context context) {
        preferences = context.getSharedPreferences("playback", Context.MODE_PRIVATE);
    }

    boolean audioOnly() {
        return preferences.getBoolean(AUDIO_ONLY, false);
    }

    void setAudioOnly(boolean enabled) {
        preferences.edit().putBoolean(AUDIO_ONLY, enabled).apply();
    }

    int passthrough() {
        return preferences.getInt(PASSTHROUGH, AvpPlayer.PASSTHROUGH_AUTO);
    }

    void setPassthrough(int policy) {
        preferences.edit().putInt(PASSTHROUGH, policy).apply();
    }

    boolean aacOffloadAdtsEnabled() {
        return preferences.getBoolean("aac_offload_adts", false);
    }

    void setAacOffloadAdtsEnabled(boolean enabled) {
        preferences.edit().putBoolean("aac_offload_adts", enabled).apply();
    }

    int tunnelPlayback() {
        return preferences.getInt("tunnel_playback", AvpPlayer.TUNNEL_PLAYBACK_OFF);
    }

    void setTunnelPlayback(int config) {
        preferences.edit().putInt("tunnel_playback", config).apply();
    }

    boolean mediaOnly() {
        return preferences.getBoolean(MEDIA_ONLY, true);
    }

    void setMediaOnly(boolean enabled) {
        preferences.edit().putBoolean(MEDIA_ONLY, enabled).apply();
    }

    boolean seekLogsEnabled() {
        return preferences.getBoolean(SEEK_LOGS, false);
    }

    void setSeekLogsEnabled(boolean enabled) {
        preferences.edit().putBoolean(SEEK_LOGS, enabled).apply();
    }

    boolean repeatPlayback() {
        return preferences.getBoolean(REPEAT_PLAYBACK, false);
    }

    void setRepeatPlayback(boolean enabled) {
        preferences.edit().putBoolean(REPEAT_PLAYBACK, enabled).apply();
    }

    boolean statsEnabled() {
        return preferences.getBoolean(STATS_ENABLED, false);
    }

    void setStatsEnabled(boolean enabled) {
        preferences.edit().putBoolean(STATS_ENABLED, enabled).apply();
    }
}
