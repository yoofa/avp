package io.github.yoofa.avp;

/** Receives the complete visible subtitle set on the main thread. */
public interface SubtitleOutput {
    void onCues(SubtitleCueGroup group);
}
