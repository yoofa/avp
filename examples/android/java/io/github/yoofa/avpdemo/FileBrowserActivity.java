package io.github.yoofa.avpdemo;

import android.Manifest;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.BaseAdapter;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ProgressBar;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.widget.PopupMenu;

import com.google.android.material.navigation.NavigationBarView;
import com.google.android.material.textfield.TextInputLayout;

import okhttp3.HttpUrl;

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * File browser activity modeled after SimpleBrowser. Displays storage volumes on the home screen
 * and navigates into directories to find media files for playback.
 */
public class FileBrowserActivity extends AppCompatActivity {

    private static final String TAG = "FileBrowserActivity";
    private static final int REQUEST_PERMISSION = 200;
    private static final int REQUEST_MANAGE_STORAGE = 201;
    private static final int MAX_SCAN_DEPTH = 5;

    // Views
    private View btnBack;
    private NavigationBarView navigation;
    private ExoList exolist;
    private TextView browserTitle;
    private HorizontalScrollView breadcrumbScroll;
    private LinearLayout breadcrumbContainer;
    private PlaybackSettings settings;
    private ListView listView;
    private TextView tvEmpty;
    private TextView tvStatus;

    // State
    private boolean isHome = true;
    private boolean mediaOnly;
    private String currentPath = "";
    private List<StorageUtils.StorageItem> storageItems = new ArrayList<>();
    private List<FileItem> fileItems = new ArrayList<>();
    private final Map<String, Boolean> mediaFolderCache = new HashMap<>();

    // Breadcrumb model
    private static class BreadcrumbItem {
        final String name;
        final String path;

        BreadcrumbItem(String name, String path) {
            this.name = name;
            this.path = path;
        }
    }

    private final List<BreadcrumbItem> breadcrumbs = new ArrayList<>();

    // ──────────────────────────────────────────────────────────────────────
    // Lifecycle
    // ──────────────────────────────────────────────────────────────────────

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_file_browser);

        btnBack = findViewById(R.id.btnBack);
        navigation = findViewById(R.id.browserNavigation);
        browserTitle = findViewById(R.id.browserTitle);
        breadcrumbScroll = findViewById(R.id.breadcrumbScroll);
        breadcrumbContainer = findViewById(R.id.breadcrumbContainer);
        settings = new PlaybackSettings(this);
        mediaOnly = settings.mediaOnly();
        listView = findViewById(R.id.listView);
        tvEmpty = findViewById(R.id.tvEmpty);
        tvStatus = findViewById(R.id.tvStatus);

        btnBack.setOnClickListener(v -> navigateUp());
        findViewById(R.id.btnStorageAccess).setOnClickListener(v -> requestStoragePermission());
        setupNavigation();
        bindUrlForm();
        exolist = new ExoList(this, this::openMediaFile);

        listView.setOnItemClickListener(
                (parent, view, position, id) -> {
                    if (isHome) {
                        if (position < storageItems.size()) {
                            navigateTo(storageItems.get(position).path);
                        }
                    } else {
                        if (position < fileItems.size()) {
                            FileItem item = fileItems.get(position);
                            if (item.isDirectory) {
                                navigateTo(item.path);
                            } else {
                                openMediaFile(item.path);
                            }
                        }
                    }
                });

        loadStorageList();
        if (savedInstanceState != null) {
            String path = savedInstanceState.getString("storage_path");
            if (path != null && !path.isEmpty()) navigateTo(path);
            exolist.restore(savedInstanceState);
            int selected = savedInstanceState.getInt("navigation_item", R.id.navHome);
            if (selected != R.id.navUrl && selected != R.id.navExolist) selected = R.id.navHome;
            showPane(selected);
            navigation.getMenu().findItem(selected).setChecked(true);
        } else if (getIntent().getBooleanExtra(MainActivity.EXTRA_SHOW_URL, false)) {
            navigation.setSelectedItemId(R.id.navUrl);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        findViewById(R.id.btnStorageAccess)
                .setVisibility(canBrowseStorage() ? View.GONE : View.VISIBLE);
        if (mediaOnly != settings.mediaOnly()) {
            mediaOnly = settings.mediaOnly();
            mediaFolderCache.clear();
            if (!isHome) loadFiles(currentPath);
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putString("storage_path", currentPath);
        state.putInt("navigation_item", navigation.getSelectedItemId());
        exolist.save(state);
    }

    @Override
    protected void onDestroy() {
        exolist.cancel();
        super.onDestroy();
    }

    @Override
    public void onBackPressed() {
        if (navigation.getSelectedItemId() != R.id.navHome) {
            navigation.setSelectedItemId(R.id.navHome);
            if (!navigation.isInTouchMode()) navigation.findViewById(R.id.navHome).requestFocus();
        } else if (!navigateUp()) {
            super.onBackPressed();
        }
    }

    @Override
    public void onRequestPermissionsResult(
            int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_PERMISSION) {
            boolean granted =
                    grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (granted) {
                loadStorageList();
            } else {
                Toast.makeText(
                                this,
                                "Storage permission required to browse files",
                                Toast.LENGTH_SHORT)
                        .show();
            }
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQUEST_MANAGE_STORAGE) {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                    && Environment.isExternalStorageManager()) {
                loadStorageList();
            }
        }
    }

    // ──────────────────────────────────────────────────────────────────────
    // Permissions
    // ──────────────────────────────────────────────────────────────────────

    private boolean canBrowseStorage() {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                ? Environment.isExternalStorageManager()
                : checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                        == PackageManager.PERMISSION_GRANTED;
    }

    private void requestStoragePermission() {
        if (canBrowseStorage()) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                Intent intent =
                        new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION)
                                .setData(Uri.parse("package:" + getPackageName()));
                startActivityForResult(intent, REQUEST_MANAGE_STORAGE);
            } catch (ActivityNotFoundException ignored) {
                Toast.makeText(this, R.string.storage_access_unavailable, Toast.LENGTH_SHORT)
                        .show();
            }
        } else {
            requestPermissions(
                    new String[] {Manifest.permission.READ_EXTERNAL_STORAGE}, REQUEST_PERMISSION);
        }
    }

    private void setupNavigation() {
        navigation.setOnItemSelectedListener(
                item -> {
                    if (item.getItemId() == R.id.navSettings) {
                        startActivity(new Intent(this, SettingsActivity.class));
                        return false;
                    }
                    showPane(item.getItemId());
                    if (item.getItemId() == R.id.navHome) loadStorageList();
                    return true;
                });
        navigation.setOnItemReselectedListener(
                item -> {
                    if (item.getItemId() == R.id.navHome) loadStorageList();
                });
    }

    private void showPane(int item) {
        View urlPane = findViewById(R.id.urlPane);
        if (item != R.id.navUrl && urlPane.getVisibility() == View.VISIBLE) {
            getSystemService(InputMethodManager.class)
                    .hideSoftInputFromWindow(urlPane.getWindowToken(), 0);
        }
        findViewById(R.id.homePane).setVisibility(item == R.id.navHome ? View.VISIBLE : View.GONE);
        urlPane.setVisibility(item == R.id.navUrl ? View.VISIBLE : View.GONE);
        findViewById(R.id.exolistPane)
                .setVisibility(item == R.id.navExolist ? View.VISIBLE : View.GONE);
        if (item == R.id.navExolist) exolist.show();
    }

    private void bindUrlForm() {
        TextInputLayout field = findViewById(R.id.urlField);
        EditText address = findViewById(R.id.editFilePath);
        View confirm = findViewById(R.id.btnPlay);
        confirm.setOnClickListener(
                v -> {
                    HttpUrl url = HttpUrl.parse(address.getText().toString().trim());
                    if (url == null) {
                        field.setError(getString(R.string.invalid_media_url));
                        address.requestFocus();
                        return;
                    }
                    field.setError(null);
                    if (ExoList.isCatalog(url)) {
                        exolist.load(url);
                        navigation.setSelectedItemId(R.id.navExolist);
                        if (!navigation.isInTouchMode()) {
                            navigation.findViewById(R.id.navExolist).requestFocus();
                        }
                    } else {
                        openMediaFile(url.toString());
                    }
                });
        field.setEndIconOnClickListener(
                v -> {
                    PopupMenu presets = new PopupMenu(this, field, Gravity.END);
                    presets.getMenu().add(0, 0, 0, R.string.exolist_preset_exoplayer);
                    presets.getMenu().add(0, 1, 1, R.string.exolist_preset_default);
                    presets.setOnMenuItemClickListener(
                            item -> {
                                String url =
                                        item.getItemId() == 0
                                                ? ExoList.EXOPLAYER_URL
                                                : ExoList.DEFAULT_URL.toString();
                                address.setText(url);
                                address.setSelection(url.length());
                                field.setError(null);
                                return true;
                            });
                    presets.show();
                });
        address.setOnEditorActionListener(
                (view, action, event) -> {
                    if (action != EditorInfo.IME_ACTION_GO) return false;
                    confirm.performClick();
                    return true;
                });
    }

    // ──────────────────────────────────────────────────────────────────────
    // Navigation
    // ──────────────────────────────────────────────────────────────────────

    private void loadStorageList() {
        isHome = true;
        findViewById(R.id.breadcrumbBar).setVisibility(View.GONE);
        browserTitle.setText(R.string.storage);
        currentPath = "";
        storageItems = StorageUtils.getStorageList(this);

        breadcrumbs.clear();
        breadcrumbs.add(new BreadcrumbItem("Home", ""));
        updateBreadcrumbsUI();

        listView.setAdapter(new StorageAdapter());
        tvEmpty.setText(R.string.no_storage);
        tvEmpty.setVisibility(storageItems.isEmpty() ? View.VISIBLE : View.GONE);
        tvStatus.setText(
                getResources()
                        .getQuantityString(
                                R.plurals.storage_volume_count,
                                storageItems.size(),
                                storageItems.size()));
    }

    private void navigateTo(String path) {
        if (path == null || path.isEmpty()) {
            loadStorageList();
            return;
        }
        File dir = new File(path);
        if (!dir.exists() || !dir.isDirectory()) return;
        if (!dir.canRead() && !canBrowseStorage()) {
            requestStoragePermission();
            return;
        }

        isHome = false;
        findViewById(R.id.breadcrumbBar).setVisibility(View.VISIBLE);
        currentPath = path;
        loadFiles(path);
        updateBreadcrumbs(path);
        if (!listView.isInTouchMode()) {
            (fileItems.isEmpty() ? btnBack : listView).requestFocus();
        }
    }

    private boolean navigateUp() {
        if (isHome) return false;

        // Check if we are at a storage root
        for (StorageUtils.StorageItem si : storageItems) {
            if (si.path.equals(currentPath)) {
                loadStorageList();
                return true;
            }
        }

        File parent = new File(currentPath).getParentFile();
        if (parent != null && parent.exists()) {
            String previousPath = currentPath;
            navigateTo(parent.getAbsolutePath());
            for (int i = 0; i < fileItems.size(); i++) {
                if (fileItems.get(i).path.equals(previousPath)) {
                    listView.setSelection(i);
                    break;
                }
            }
            return true;
        }

        loadStorageList();
        return true;
    }

    private void openMediaFile(String path) {
        Intent intent = new Intent(this, PlayerActivity.class);
        intent.putExtra(PlayerActivity.EXTRA_FILE_PATH, path);
        startActivity(intent);
    }

    // ──────────────────────────────────────────────────────────────────────
    // File loading
    // ──────────────────────────────────────────────────────────────────────

    private void loadFiles(String path) {
        File directory = new File(path);
        File[] children = directory.listFiles();
        boolean showMediaOnly = mediaOnly;
        List<FileItem> items = new ArrayList<>();

        if (children != null) {
            for (File f : children) {
                // Skip hidden files
                if (f.isHidden() || f.getName().startsWith(".")) continue;

                FileItem item = FileItem.fromFile(f);

                if (showMediaOnly) {
                    if (item.isDirectory) {
                        if (containsMediaFiles(f, 0)) {
                            items.add(item);
                        }
                    } else {
                        if (MimeTypeUtils.isMedia(MimeTypeUtils.getExtension(item.name))) {
                            items.add(item);
                        }
                    }
                } else {
                    items.add(item);
                }
            }
        }

        // Sort: directories first, then alphabetical
        Collections.sort(
                items,
                (a, b) -> {
                    if (a.isDirectory != b.isDirectory) {
                        return a.isDirectory ? -1 : 1;
                    }
                    return a.name.compareToIgnoreCase(b.name);
                });

        fileItems = items;
        listView.setAdapter(new FileAdapter());
        tvEmpty.setText(showMediaOnly ? R.string.no_media_in_folder : R.string.empty_folder);
        tvEmpty.setVisibility(items.isEmpty() ? View.VISIBLE : View.GONE);

        int dirCount = 0;
        int fileCount = 0;
        for (FileItem fi : items) {
            if (fi.isDirectory) dirCount++;
            else fileCount++;
        }
        tvStatus.setText(
                getResources().getQuantityString(R.plurals.folder_count, dirCount, dirCount)
                        + "  ·  "
                        + getResources()
                                .getQuantityString(R.plurals.file_count, fileCount, fileCount));
    }

    /**
     * Recursively checks if a directory contains media files.
     *
     * @param directory the directory to check
     * @param depth current recursion depth
     * @return true if media files found within MAX_SCAN_DEPTH levels
     */
    private boolean containsMediaFiles(File directory, int depth) {
        String key = directory.getAbsolutePath();
        Boolean cached = mediaFolderCache.get(key);
        if (cached != null) return cached;

        if (depth > MAX_SCAN_DEPTH) return true;

        try {
            File[] files = directory.listFiles();
            if (files == null) {
                mediaFolderCache.put(key, false);
                return false;
            }
            for (File f : files) {
                if (f.isHidden() || f.getName().startsWith(".")) continue;
                if (f.isDirectory()) {
                    if (containsMediaFiles(f, depth + 1)) {
                        mediaFolderCache.put(key, true);
                        return true;
                    }
                } else {
                    if (MimeTypeUtils.isMedia(MimeTypeUtils.getExtension(f.getName()))) {
                        mediaFolderCache.put(key, true);
                        return true;
                    }
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "Cannot scan directory: " + key, e);
        }
        mediaFolderCache.put(key, false);
        return false;
    }

    // ──────────────────────────────────────────────────────────────────────
    // Breadcrumb navigation
    // ──────────────────────────────────────────────────────────────────────

    private void updateBreadcrumbs(String path) {
        breadcrumbs.clear();
        breadcrumbs.add(new BreadcrumbItem(getString(R.string.storage), ""));

        // Find which storage root this path belongs to
        StorageUtils.StorageItem storage = null;
        for (StorageUtils.StorageItem si : storageItems) {
            if (path.equals(si.path) || path.startsWith(si.path + "/")) {
                storage = si;
                break;
            }
        }

        if (storage != null) {
            breadcrumbs.add(new BreadcrumbItem(storage.name, storage.path));
            String relative = path.substring(storage.path.length());
            if (relative.startsWith("/")) relative = relative.substring(1);
            if (!relative.isEmpty()) {
                String buildPath = storage.path;
                for (String segment : relative.split("/")) {
                    if (!segment.isEmpty()) {
                        buildPath = buildPath + "/" + segment;
                        breadcrumbs.add(new BreadcrumbItem(segment, buildPath));
                    }
                }
            }
        }
        browserTitle.setText(
                breadcrumbs.size() > 1
                        ? breadcrumbs.get(breadcrumbs.size() - 1).name
                        : new File(path).getName());
        updateBreadcrumbsUI();
    }

    private void updateBreadcrumbsUI() {
        breadcrumbContainer.removeAllViews();
        for (int i = 0; i < breadcrumbs.size(); i++) {
            final BreadcrumbItem item = breadcrumbs.get(i);
            boolean isLast = (i == breadcrumbs.size() - 1);

            // Add separator arrow (except before first item)
            if (i > 0) {
                TextView arrow = new TextView(this);
                arrow.setText(" › ");
                arrow.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
                arrow.setTextColor(getColor(R.color.avp_muted));
                arrow.setGravity(Gravity.CENTER_VERTICAL);
                breadcrumbContainer.addView(arrow);
            }

            TextView tv = new TextView(this);
            tv.setText(item.name);
            tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
            tv.setTextColor(getColor(isLast ? R.color.avp_text : R.color.avp_primary));
            tv.setGravity(Gravity.CENTER_VERTICAL);
            int pad = dpToPx(4);
            tv.setPadding(pad, pad, pad, pad);

            if (!isLast) {
                tv.setFocusable(true);
                tv.setBackgroundResource(R.drawable.control_focus);
                tv.setOnClickListener(
                        v -> {
                            if (item.path.isEmpty()) {
                                loadStorageList();
                            } else {
                                navigateTo(item.path);
                            }
                        });
            }
            breadcrumbContainer.addView(tv);
        }

        // Scroll to end
        breadcrumbScroll.post(
                () ->
                        breadcrumbScroll.scrollTo(
                                breadcrumbScroll.getLayoutDirection() == View.LAYOUT_DIRECTION_RTL
                                        ? 0
                                        : breadcrumbContainer.getWidth(),
                                0));
    }

    // ──────────────────────────────────────────────────────────────────────
    // Adapters
    // ──────────────────────────────────────────────────────────────────────

    /** Adapter for the storage volume list (home screen). */
    private class StorageAdapter extends BaseAdapter {
        @Override
        public int getCount() {
            return storageItems.size();
        }

        @Override
        public StorageUtils.StorageItem getItem(int position) {
            return storageItems.get(position);
        }

        @Override
        public long getItemId(int position) {
            return position;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            View view = convertView;
            if (view == null) {
                view = getLayoutInflater().inflate(R.layout.item_storage, parent, false);
            }
            StorageUtils.StorageItem item = getItem(position);

            ImageView icon = view.findViewById(R.id.storageIcon);
            TextView name = view.findViewById(R.id.tvStorageName);
            TextView space = view.findViewById(R.id.tvStorageSpace);
            ProgressBar pb = view.findViewById(R.id.pbStorageSpace);

            switch (item.type) {
                case INTERNAL:
                    icon.setImageResource(R.drawable.storage_internal);
                    break;
                case SD_CARD:
                    icon.setImageResource(R.drawable.storage_card);
                    break;
                case USB:
                    icon.setImageResource(R.drawable.storage_external);
                    break;
            }
            name.setText(item.name);

            long used = item.totalSpace - item.freeSpace;
            pb.setVisibility(item.totalSpace > 0 ? View.VISIBLE : View.GONE);
            if (item.totalSpace > 0) {
                space.setText(
                        getString(
                                R.string.storage_space,
                                StorageUtils.formatFileSize(used),
                                StorageUtils.formatFileSize(item.totalSpace)));
                pb.setProgress((int) (used * 100 / item.totalSpace));
            } else {
                space.setText(R.string.unknown_storage_space);
            }
            return view;
        }
    }

    /** Adapter for the file/directory list. */
    private class FileAdapter extends BaseAdapter {
        @Override
        public int getCount() {
            return fileItems.size();
        }

        @Override
        public FileItem getItem(int position) {
            return fileItems.get(position);
        }

        @Override
        public long getItemId(int position) {
            return position;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            View view = convertView;
            if (view == null) {
                view = getLayoutInflater().inflate(R.layout.item_file, parent, false);
            }
            FileItem item = getItem(position);

            ImageView icon = view.findViewById(R.id.tvFileIcon);
            TextView name = view.findViewById(R.id.tvFileName);
            TextView info = view.findViewById(R.id.tvFileInfo);

            if (item.isDirectory) {
                icon.setImageResource(R.drawable.ic_folder);
                int mediaCount = countImmediateMedia(item.file);
                info.setText(mediaCount + " media file(s)");
            } else {
                MimeTypeUtils.MediaType mt = MimeTypeUtils.getMediaType(item.name, false);
                switch (mt) {
                    case VIDEO:
                        icon.setImageResource(R.drawable.ic_video);
                        break;
                    case AUDIO:
                        icon.setImageResource(R.drawable.ic_audio);
                        break;
                    default:
                        icon.setImageResource(R.drawable.ic_file);
                        break;
                }
                info.setText(
                        StorageUtils.formatFileSize(item.size)
                                + "  ·  "
                                + StorageUtils.formatDate(item.lastModified));
            }
            name.setText(item.name);
            return view;
        }

        private int countImmediateMedia(File dir) {
            try {
                File[] files = dir.listFiles();
                if (files == null) return 0;
                int count = 0;
                for (File f : files) {
                    if (f.isHidden() || f.getName().startsWith(".")) continue;
                    if (f.isDirectory()) {
                        count++;
                    } else if (MimeTypeUtils.isMedia(MimeTypeUtils.getExtension(f.getName()))) {
                        count++;
                    }
                }
                return count;
            } catch (Exception e) {
                return 0;
            }
        }
    }

    // ──────────────────────────────────────────────────────────────────────
    // Helpers
    // ──────────────────────────────────────────────────────────────────────

    private int dpToPx(int dp) {
        return (int)
                TypedValue.applyDimension(
                        TypedValue.COMPLEX_UNIT_DIP, dp, getResources().getDisplayMetrics());
    }
}
