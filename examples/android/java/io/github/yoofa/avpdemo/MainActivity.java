package io.github.yoofa.avpdemo;

import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;

import androidx.appcompat.app.AppCompatActivity;

/** Entry point for media links and files opened from other apps. */
public class MainActivity extends AppCompatActivity {
    static final String EXTRA_SHOW_URL = "show_url";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Uri uri = getIntent().getData();
        Intent next;
        if (uri == null) {
            next = new Intent(this, FileBrowserActivity.class).putExtra(EXTRA_SHOW_URL, true);
        } else {
            next = new Intent(this, PlayerActivity.class);
            if ("content".equals(uri.getScheme())) {
                next.setData(uri).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } else {
                next.putExtra(PlayerActivity.EXTRA_FILE_PATH, uri.toString());
                next.putExtra(
                        PlayerActivity.EXTRA_AUDIO_ONLY,
                        uri.isHierarchical() && uri.getBooleanQueryParameter("audio_only", false));
            }
        }
        startActivity(next);
        finish();
    }
}
