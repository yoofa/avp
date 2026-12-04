package io.github.yoofa.avpdemo;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseExpandableListAdapter;
import android.widget.ExpandableListView;
import android.widget.ImageView;
import android.widget.TextView;

import okhttp3.Call;
import okhttp3.Callback;
import okhttp3.HttpUrl;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.Response;
import okhttp3.ResponseBody;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.function.Consumer;

final class ExoList extends BaseExpandableListAdapter {
    static final HttpUrl DEFAULT_URL = HttpUrl.get("https://mtest.youfa.site/index.json");
    static final String EXOPLAYER_URL =
            "https://raw.githubusercontent.com/androidx/media/release/"
                    + "demos/main/src/main/assets/media.exolist.json";

    private static final OkHttpClient HTTP = new OkHttpClient();

    private static final class Sample {
        final String name;
        final HttpUrl url;
        final int unavailableReason;

        Sample(String name, HttpUrl url, int unavailableReason) {
            this.name = name;
            this.url = url;
            this.unavailableReason = unavailableReason;
        }
    }

    private static final class Group {
        final String name;
        final List<Sample> samples = new ArrayList<>();

        Group(String name) {
            this.name = name;
        }
    }

    private final Activity activity;
    private final ExpandableListView list;
    private final TextView status;
    private final TextView source;
    private final View retry;
    private List<Group> groups = Collections.emptyList();
    private HttpUrl url;
    private Call request;
    private ArrayList<String> pendingExpandedGroups;

    ExoList(Activity activity, Consumer<String> play) {
        this.activity = activity;
        list = activity.findViewById(R.id.exolistEntries);
        status = activity.findViewById(R.id.exolistEmpty);
        source = activity.findViewById(R.id.exolistSource);
        retry = activity.findViewById(R.id.exolistRetry);
        retry.setOnClickListener(v -> load(url, pendingExpandedGroups));
        list.setSaveEnabled(false);
        list.setOnChildClickListener(
                (parent, view, group, child, id) -> {
                    Sample sample = getChild(group, child);
                    if (sample.unavailableReason == 0) play.accept(sample.url.toString());
                    return true;
                });
    }

    static boolean isCatalog(HttpUrl url) {
        return url.encodedPath().toLowerCase(Locale.ROOT).endsWith("exolist.json")
                || (url.host().equals(DEFAULT_URL.host())
                        && url.encodedPath().equals(DEFAULT_URL.encodedPath()));
    }

    void show() {
        if (url == null) load(DEFAULT_URL);
    }

    void load(HttpUrl newUrl) {
        load(newUrl, null);
    }

    void restore(Bundle state) {
        HttpUrl savedUrl = HttpUrl.parse(state.getString("exolist_url", ""));
        if (savedUrl != null) load(savedUrl, state.getStringArrayList("exolist_expanded_groups"));
    }

    void save(Bundle state) {
        if (url == null) return;
        state.putString("exolist_url", url.toString());
        ArrayList<String> expanded = pendingExpandedGroups;
        if (expanded == null) {
            expanded = new ArrayList<>();
            for (int i = 0; i < groups.size(); i++) {
                if (list.isGroupExpanded(i)) expanded.add(groups.get(i).name);
            }
        }
        state.putStringArrayList("exolist_expanded_groups", expanded);
    }

    void cancel() {
        if (request != null) {
            request.cancel();
            request = null;
        }
    }

    private void load(HttpUrl newUrl, ArrayList<String> expanded) {
        cancel();
        url = newUrl;
        pendingExpandedGroups = expanded;
        source.setText(newUrl.host() + newUrl.encodedPath());
        list.setAdapter((ExoList) null);
        groups = Collections.emptyList();
        showStatus(R.string.exolist_loading, false);

        request = HTTP.newCall(new Request.Builder().url(newUrl).build());
        request.enqueue(
                new Callback() {
                    @Override
                    public void onFailure(Call call, IOException error) {
                        reportError(call, error);
                    }

                    @Override
                    public void onResponse(Call call, Response response) {
                        List<Group> loaded;
                        try (Response result = response) {
                            ResponseBody body = result.body();
                            if (!result.isSuccessful() || body == null) {
                                throw new IOException("HTTP " + result.code());
                            }
                            loaded = parse(body.string(), result.request().url());
                        } catch (IOException | JSONException error) {
                            reportError(call, error);
                            return;
                        }
                        activity.runOnUiThread(() -> applyCatalog(call, loaded));
                    }
                });
    }

    private static List<Group> parse(String json, HttpUrl baseUrl) throws JSONException {
        JSONArray catalog = new JSONArray(json);
        List<Group> groups = new ArrayList<>();
        for (int i = 0; i < catalog.length(); i++) {
            JSONObject category = catalog.getJSONObject(i);
            Group group = new Group(category.getString("name"));
            JSONArray samples = category.getJSONArray("samples");
            for (int j = 0; j < samples.length(); j++) {
                JSONObject entry = samples.getJSONObject(j);
                String address = entry.optString("uri").trim();
                HttpUrl url = address.isEmpty() ? null : baseUrl.resolve(address);
                int unavailableReason = 0;
                if (entry.has("drm_scheme") || entry.has("drm_license_uri")) {
                    unavailableReason = R.string.exolist_drm;
                } else if (entry.has("playlist")) {
                    unavailableReason = R.string.exolist_playlist;
                } else if (url == null) {
                    unavailableReason = R.string.invalid_media_url;
                }
                group.samples.add(new Sample(entry.getString("name"), url, unavailableReason));
            }
            if (!group.samples.isEmpty()) groups.add(group);
        }
        return groups;
    }

    private void reportError(Call call, Exception error) {
        activity.runOnUiThread(
                () -> {
                    if (request != call) return;
                    Log.w("ExoList", "Could not load the catalog", error);
                    request = null;
                    showStatus(R.string.exolist_load_failed, true);
                });
    }

    private void applyCatalog(Call call, List<Group> loaded) {
        if (request != call) return;
        request = null;
        groups = loaded;
        if (groups.isEmpty()) {
            showStatus(R.string.exolist_empty, false);
        } else {
            list.setAdapter(this);
            list.setVisibility(View.VISIBLE);
            status.setVisibility(View.GONE);
            if (pendingExpandedGroups != null) {
                for (int i = 0; i < groups.size(); i++) {
                    if (pendingExpandedGroups.contains(groups.get(i).name)) {
                        list.expandGroup(i);
                    }
                }
            }
        }
        pendingExpandedGroups = null;
    }

    private void showStatus(int message, boolean canRetry) {
        list.setVisibility(View.GONE);
        status.setText(message);
        status.setVisibility(View.VISIBLE);
        retry.setVisibility(canRetry ? View.VISIBLE : View.GONE);
    }

    @Override
    public int getGroupCount() {
        return groups.size();
    }

    @Override
    public int getChildrenCount(int group) {
        return getGroup(group).samples.size();
    }

    @Override
    public Group getGroup(int group) {
        return groups.get(group);
    }

    @Override
    public Sample getChild(int group, int child) {
        return getGroup(group).samples.get(child);
    }

    @Override
    public long getGroupId(int group) {
        return group;
    }

    @Override
    public long getChildId(int group, int child) {
        return child;
    }

    @Override
    public boolean hasStableIds() {
        return false;
    }

    @Override
    public boolean isChildSelectable(int group, int child) {
        return getChild(group, child).unavailableReason == 0;
    }

    @Override
    public boolean areAllItemsEnabled() {
        return false;
    }

    @Override
    public View getGroupView(int group, boolean expanded, View recycled, ViewGroup parent) {
        View row =
                recycled != null
                        ? recycled
                        : activity.getLayoutInflater()
                                .inflate(R.layout.item_exolist_heading, parent, false);
        TextView name = row.findViewById(R.id.exolistGroupName);
        ImageView indicator = row.findViewById(R.id.exolistGroupIndicator);
        name.setText(getGroup(group).name);
        indicator.setRotation(expanded ? 180 : 0);
        return row;
    }

    @Override
    public View getChildView(int group, int child, boolean last, View recycled, ViewGroup parent) {
        View row =
                recycled != null
                        ? recycled
                        : activity.getLayoutInflater().inflate(R.layout.item_file, parent, false);
        Sample sample = getChild(group, child);
        ImageView icon = row.findViewById(R.id.tvFileIcon);
        TextView title = row.findViewById(R.id.tvFileName);
        TextView summary = row.findViewById(R.id.tvFileInfo);
        icon.setImageResource(R.drawable.ic_play);
        title.setText(sample.name);
        if (sample.unavailableReason == 0) {
            summary.setText(sample.url.host());
        } else {
            summary.setText(sample.unavailableReason);
        }
        row.setAlpha(sample.unavailableReason == 0 ? 1f : 0.6f);
        return row;
    }
}
