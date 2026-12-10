package io.github.yoofa.avp;

import android.graphics.Bitmap;
import android.graphics.Typeface;
import android.text.Spannable;
import android.text.SpannableString;
import android.text.style.BackgroundColorSpan;
import android.text.style.ForegroundColorSpan;
import android.text.style.StyleSpan;
import android.text.style.UnderlineSpan;

import org.jni_zero.CalledByNative;
import org.jni_zero.JniType;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public final class SubtitleCueGroup {
    public final long positionUs;
    public final long generation;
    public final long sequence;

    public static final class Cue {
        public final String text;
        public final Bitmap bitmap;
        final CharSequence styledText;
        // Normalized video coordinates. NaN x means automatic text layout.
        public final boolean viewport;
        public final float anchorX;
        public final float anchorY;
        public final int canvasWidth;
        public final int canvasHeight;
        public final float x;
        public final float y;
        public final float width;
        public final float height;

        Cue(
                String text,
                CharSequence styledText,
                Bitmap bitmap,
                float x,
                float y,
                float width,
                float height,
                boolean viewport,
                float anchorX,
                float anchorY,
                int canvasWidth,
                int canvasHeight) {
            this.viewport = viewport;
            this.anchorX = anchorX;
            this.anchorY = anchorY;
            this.canvasWidth = canvasWidth;
            this.canvasHeight = canvasHeight;
            this.text = text;
            this.styledText = styledText;
            this.bitmap = bitmap;
            this.x = x;
            this.y = y;
            this.width = width;
            this.height = height;
        }
    }

    private final ArrayList<Cue> entries = new ArrayList<>();
    public final List<Cue> cues = Collections.unmodifiableList(entries);
    public final int viewportWidth;
    public final int viewportHeight;
    public final float videoLeft;
    public final float videoTop;
    public final float videoRight;
    public final float videoBottom;

    SubtitleCueGroup(long positionUs, long generation, long sequence) {
        this(positionUs, generation, sequence, 0, 0, 0, 0, 0, 0);
    }

    @CalledByNative
    SubtitleCueGroup(
            long positionUs,
            long generation,
            long sequence,
            int w,
            int h,
            float l,
            float t,
            float r,
            float b) {
        this.viewportWidth = w;
        this.viewportHeight = h;
        this.videoLeft = l;
        this.videoTop = t;
        this.videoRight = r;
        this.videoBottom = b;
        this.positionUs = positionUs;
        this.generation = generation;
        this.sequence = sequence;
    }

    @CalledByNative
    private void addText(
            @JniType("std::string") String text,
            @JniType("std::vector<int32_t>") int[] styles,
            float x,
            float y,
            float width,
            float height,
            boolean viewport,
            float anchorX,
            float anchorY,
            int canvasWidth,
            int canvasHeight) {
        CharSequence styledText = text;
        if (styles.length > 0) {
            SpannableString styled = new SpannableString(text);
            for (int i = 0; i + 4 < styles.length; i += 5) {
                int start = styles[i];
                int end = styles[i + 1];
                int flags = styles[i + 2];
                if (start < 0 || end <= start || end > styled.length()) continue;
                int font =
                        ((flags & 1) != 0 ? Typeface.BOLD : 0)
                                | ((flags & 2) != 0 ? Typeface.ITALIC : 0);
                if (font != 0) {
                    styled.setSpan(
                            new StyleSpan(font), start, end, Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
                }
                if ((flags & 4) != 0) {
                    styled.setSpan(
                            new UnderlineSpan(), start, end, Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
                }
                if ((flags & 8) != 0) {
                    styled.setSpan(
                            new ForegroundColorSpan(styles[i + 3]),
                            start,
                            end,
                            Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
                }
                if ((flags & 16) != 0) {
                    styled.setSpan(
                            new BackgroundColorSpan(styles[i + 4]),
                            start,
                            end,
                            Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
                }
            }
            styledText = styled;
        }
        entries.add(
                new Cue(
                        text,
                        styledText,
                        null,
                        x,
                        y,
                        width,
                        height,
                        viewport,
                        anchorX,
                        anchorY,
                        canvasWidth,
                        canvasHeight));
    }

    @CalledByNative
    private void addBitmap(
            @JniType("std::vector<int32_t>") int[] argb,
            int w,
            int h,
            float x,
            float y,
            float width,
            float height,
            boolean viewport,
            float anchorX,
            float anchorY,
            int canvasWidth,
            int canvasHeight) {
        entries.add(
                new Cue(
                        null,
                        null,
                        Bitmap.createBitmap(argb, w, h, Bitmap.Config.ARGB_8888),
                        x,
                        y,
                        width,
                        height,
                        viewport,
                        anchorX,
                        anchorY,
                        canvasWidth,
                        canvasHeight));
    }
}
