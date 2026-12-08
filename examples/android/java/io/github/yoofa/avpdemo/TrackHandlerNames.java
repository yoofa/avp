package io.github.yoofa.avpdemo;

import java.util.Locale;

final class TrackHandlerNames {
    private static final String[] GENERIC_NAMES = {
        "videohandler",
        "video handler",
        "soundhandler",
        "sound handler",
        "audiohandler",
        "subtitlehandler",
        "texthandler",
        "datahandler",
        "core media",
    };

    private TrackHandlerNames() {}

    static boolean isGeneric(String name) {
        String normalized = name.toLowerCase(Locale.ROOT);
        for (String genericName : GENERIC_NAMES) {
            if (normalized.contains(genericName)) return true;
        }
        return false;
    }
}
