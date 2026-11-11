package io.github.yoofa.avpdemo;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.widget.Button;
import android.widget.EditText;
import android.widget.Toast;

import java.io.File;

/** Main activity with a simple file path input for media playback. */
public class MainActivity extends Activity {

    private EditText editFilePath;
    private Button btnPlay;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);

        editFilePath = findViewById(R.id.editFilePath);
        btnPlay = findViewById(R.id.btnPlay);

        editFilePath.setHint("https://.../playlist.m3u8 or /sdcard/Movies/test.mp4");

        btnPlay.setOnClickListener(
                v -> {
                    String path = editFilePath.getText().toString().trim();
                    if (path.isEmpty()) {
                        Toast.makeText(this, "Please enter a file path or URL", Toast.LENGTH_SHORT)
                                .show();
                        return;
                    }
                    if (!isRemoteUrl(path) && !new File(path).exists()) {
                        Toast.makeText(this, "File not found: " + path, Toast.LENGTH_SHORT).show();
                        return;
                    }
                    startPlayer(path);
                });

        handleIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
    }

    private void handleIntent(Intent intent) {
        if (intent == null) return;
        Uri data = intent.getData();
        if (data == null) return;
        String path = data.toString();
        if ("content".equals(data.getScheme())) {
            startActivity(
                    new Intent(this, PlayerActivity.class)
                            .setData(data)
                            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
            finish();
            return;
        }
        boolean audioOnly =
                data.isHierarchical() && data.getBooleanQueryParameter("audio_only", false);
        if (path != null) {
            editFilePath.setText(path);
            startPlayer(path, audioOnly);
        }
    }

    private boolean isRemoteUrl(String path) {
        return path.startsWith("http://") || path.startsWith("https://");
    }

    private void startPlayer(String path) {
        startPlayer(path, false);
    }

    private void startPlayer(String path, boolean audioOnly) {
        Intent intent = new Intent(this, PlayerActivity.class);
        intent.putExtra(PlayerActivity.EXTRA_FILE_PATH, path);
        intent.putExtra(PlayerActivity.EXTRA_AUDIO_ONLY, audioOnly);
        startActivity(intent);
    }
}
