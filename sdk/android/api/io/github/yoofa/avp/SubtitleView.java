package io.github.yoofa.avp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.util.AttributeSet;
import android.view.View;

import java.util.ArrayList;

/** Transparent viewport overlay. Set the displayed surface bounds in local coordinates. */
public final class SubtitleView extends View implements SubtitleOutput {
    private final RectF video = new RectF();
    private final RectF destination = new RectF();
    private final TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
    private final Paint bitmapPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final ArrayList<StaticLayout> lines = new ArrayList<>();
    private SubtitleCueGroup group = new SubtitleCueGroup(0, 0, 0);

    public SubtitleView(Context context, AttributeSet attributes) {
        super(context, attributes);
        paint.setColor(Color.WHITE);
        paint.setShadowLayer(3, 1, 1, Color.BLACK);
        setFocusable(false);
        setClickable(false);
    }

    public void setVideoRect(float left, float top, float right, float bottom) {
        video.set(left, top, right, bottom);
        layoutCues();
    }

    @Override
    public void onCues(SubtitleCueGroup group) {
        this.group = group;
        if (group.viewportWidth > 0)
            video.set(group.videoLeft, group.videoTop, group.videoRight, group.videoBottom);
        layoutCues();
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        layoutCues();
    }

    private void layoutCues() {
        float w = video.isEmpty() ? getWidth() : video.width();
        float h = video.isEmpty() ? getHeight() : video.height();
        paint.setTextSize(Math.max(1, h * 0.052f));
        lines.clear();
        for (SubtitleCueGroup.Cue cue : group.cues) {
            int width =
                    Math.max(
                            1,
                            Math.round(
                                    (cue.viewport ? getWidth() : w)
                                            * (Float.isNaN(cue.x) ? 0.9f : cue.width)));
            lines.add(
                    cue.text == null
                            ? null
                            : StaticLayout.Builder.obtain(
                                            cue.styledText, 0, cue.text.length(), paint, width)
                                    .setAlignment(Layout.Alignment.ALIGN_CENTER)
                                    .setIncludePad(false)
                                    .build());
        }
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        float x = video.isEmpty() ? 0 : video.left;
        float y = video.isEmpty() ? 0 : video.top;
        float w = video.isEmpty() ? getWidth() : video.width();
        float h = video.isEmpty() ? getHeight() : video.height();
        float bottom = y + h * 0.94f;
        for (int i = 0; i < group.cues.size(); i++) {
            SubtitleCueGroup.Cue cue = group.cues.get(i);
            float cw = cue.viewport ? getWidth() : w;
            float ch = cue.viewport ? getHeight() : h;
            float left = (cue.viewport ? 0 : x) + cw * (cue.x - cue.anchorX * cue.width);
            float top = (cue.viewport ? 0 : y) + ch * cue.y;
            if (cue.bitmap != null) {
                top -= ch * cue.anchorY * cue.height;
                destination.set(left, top, left + cw * cue.width, top + ch * cue.height);
                canvas.drawBitmap(cue.bitmap, null, destination, bitmapPaint);
            } else {
                StaticLayout layout = lines.get(i);
                boolean auto = Float.isNaN(cue.x);
                if (auto) bottom -= layout.getHeight();
                canvas.save();
                canvas.translate(
                        auto ? x + (w - layout.getWidth()) / 2 : left,
                        auto ? bottom : top - cue.anchorY * layout.getHeight());
                layout.draw(canvas);
                canvas.restore();
            }
        }
    }
}
