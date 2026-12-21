package io.github.yalnie.weboswrapper;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.ProgressDialog;
import android.content.DialogInterface;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.os.Bundle;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.Menu;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.BaseAdapter;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ProgressBar;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

public class RepoStoreActivity extends Activity {
    private static final String PREFS_NAME = "repo_store_prefs";
    private static final String KEY_REPOS = "repo_urls";
    private static final int MENU_ADD_REPO_ID = 1;

    private static final String[] DEFAULT_REPOS = new String[] {
            "https://repo.webosbrew.org/api/apps.json",
            "https://yalnie.github.io/repo.json"
    };

    private static class RepoApp {
        final String id;
        final String title;
        final String version;
        final String description;
        final String iconUri;
        final String ipkUrl;
        final String repoHost;

        RepoApp(String id, String title, String version, String description,
                String iconUri, String ipkUrl, String repoHost) {
            this.id = id;
            this.title = title;
            this.version = version;
            this.description = description;
            this.iconUri = iconUri;
            this.ipkUrl = ipkUrl;
            this.repoHost = repoHost;
        }
    }

    private final List<RepoApp> apps = new ArrayList<>();
    private final Set<String> installedIds = new HashSet<>();
    private final Map<String, Bitmap> iconCache = new HashMap<>();
    private final Set<String> iconLoading = new HashSet<>();

    private RepoAdapter adapter;
    private ListView listView;
    private LinearLayout loadingContainer;
    private TextView statusText;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        if (getActionBar() != null) {
            getActionBar().setDisplayHomeAsUpEnabled(true);
            getActionBar().setTitle("Content Store");
        }

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setFitsSystemWindows(true);
        root.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        loadingContainer = new LinearLayout(this);
        loadingContainer.setOrientation(LinearLayout.VERTICAL);
        loadingContainer.setGravity(Gravity.CENTER);
        loadingContainer.setPadding(48, 48, 48, 48);
        loadingContainer.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1.0f));

        ProgressBar pb = new ProgressBar(this);
        statusText = new TextView(this);
        statusText.setText("Loading native apps from repositories...");
        statusText.setGravity(Gravity.CENTER);
        statusText.setPadding(0, 24, 0, 0);
        loadingContainer.addView(pb);
        loadingContainer.addView(statusText);

        listView = new ListView(this);
        listView.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1.0f));
        listView.setVisibility(View.GONE);

        root.addView(loadingContainer);
        root.addView(listView);
        setContentView(root);

        adapter = new RepoAdapter();
        listView.setAdapter(adapter);
        listView.setOnItemClickListener(new AdapterView.OnItemClickListener() {
            @Override
            public void onItemClick(AdapterView<?> parent, View view, int position, long id) {
                confirmAndInstall(apps.get(position));
            }
        });

        refreshInstalledIds();
        loadRepos();
    }

    @Override
    public boolean onCreateOptionsMenu(Menu menu) {
        MenuItem addRepo = menu.add(0, MENU_ADD_REPO_ID, 0, "Add Repo");
        addRepo.setIcon(R.drawable.ic_baseline_add_24);
        addRepo.setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS);
        return true;
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        if (item.getItemId() == android.R.id.home) {
            finish();
            return true;
        } else if (item.getItemId() == MENU_ADD_REPO_ID) {
            showAddRepoDialog();
            return true;
        }
        return super.onOptionsItemSelected(item);
    }

    private List<String> getRepoUrls() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        String saved = prefs.getString(KEY_REPOS, null);
        if (saved == null || saved.trim().isEmpty()) {
            return new ArrayList<>(Arrays.asList(DEFAULT_REPOS));
        }
        List<String> urls = new ArrayList<>();
        for (String line : saved.split("\n")) {
            String trimmed = line.trim();
            if (!trimmed.isEmpty() && !urls.contains(trimmed)) {
                urls.add(trimmed);
            }
        }
        return urls.isEmpty() ? new ArrayList<>(Arrays.asList(DEFAULT_REPOS)) : urls;
    }

    private void saveRepoUrls(List<String> urls) {
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .edit()
                .putString(KEY_REPOS, TextUtils.join("\n", urls))
                .apply();
    }

    private void showAddRepoDialog() {
        final EditText input = new EditText(this);
        input.setHint("https://example.com/apps.json");
        input.setSingleLine(true);
        int pad = dp(16);
        LinearLayout container = new LinearLayout(this);
        container.setPadding(pad, pad / 2, pad, 0);
        container.addView(input, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        new AlertDialog.Builder(this)
                .setTitle("Add Homebrew Repo")
                .setView(container)
                .setPositiveButton("Add", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        String url = input.getText().toString().trim();
                        if (!url.startsWith("http://") && !url.startsWith("https://")) {
                            Toast.makeText(RepoStoreActivity.this, "Enter a valid http(s) URL", Toast.LENGTH_SHORT).show();
                            return;
                        }
                        List<String> urls = getRepoUrls();
                        if (!urls.contains(url)) {
                            urls.add(url);
                            saveRepoUrls(urls);
                        }
                        loadRepos();
                    }
                })
                .setNeutralButton("Reset Defaults", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        saveRepoUrls(Arrays.asList(DEFAULT_REPOS));
                        loadRepos();
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void refreshInstalledIds() {
        installedIds.clear();
        for (IpkInstaller.GameEntry g : IpkInstaller.listInstalledGames(this)) {
            installedIds.add(g.id);
        }
    }

    private void loadRepos() {
        loadingContainer.setVisibility(View.VISIBLE);
        listView.setVisibility(View.GONE);
        statusText.setText("Loading native apps from repositories...");

        final List<String> repoUrls = getRepoUrls();
        new Thread(new Runnable() {
            @Override
            public void run() {
                final Map<String, RepoApp> merged = new LinkedHashMap<>();
                final List<String> errors = new ArrayList<>();

                for (String repoUrl : repoUrls) {
                    try {
                        String host = Uri.parse(repoUrl).getHost();
                        if (host == null) host = repoUrl;
                        String jsonStr = fetchString(repoUrl);
                        JSONObject root = new JSONObject(jsonStr);
                        JSONArray pkgs = root.optJSONArray("packages");
                        if (pkgs == null) continue;
                        for (int i = 0; i < pkgs.length(); i++) {
                            JSONObject pkg = pkgs.optJSONObject(i);
                            if (pkg == null) continue;
                            JSONObject manifest = pkg.optJSONObject("manifest");
                            if (manifest == null) continue;
                            String type = manifest.optString("type", "");
                            if (!"native".equalsIgnoreCase(type)) continue;

                            String id = pkg.optString("id", manifest.optString("id", ""));
                            String ipkUrl = manifest.optString("ipkUrl", "");
                            if (id.isEmpty() || ipkUrl.isEmpty()) continue;
                            if (merged.containsKey(id)) continue;

                            String title = pkg.optString("title", manifest.optString("title", id));
                            String version = manifest.optString("version", "");
                            String desc = pkg.optString("shortDescription", manifest.optString("appDescription", ""));
                            String iconUri = pkg.optString("iconUri", manifest.optString("iconUri", ""));

                            merged.put(id, new RepoApp(id, title, version, desc, iconUri, ipkUrl, host));
                        }
                    } catch (Exception e) {
                        errors.add(repoUrl + ": " + e.getMessage());
                    }
                }

                final List<RepoApp> sorted = new ArrayList<>(merged.values());
                Collections.sort(sorted, new Comparator<RepoApp>() {
                    @Override
                    public int compare(RepoApp a, RepoApp b) {
                        return a.title.compareToIgnoreCase(b.title);
                    }
                });

                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        apps.clear();
                        apps.addAll(sorted);
                        adapter.notifyDataSetChanged();
                        if (apps.isEmpty()) {
                            loadingContainer.setVisibility(View.VISIBLE);
                            listView.setVisibility(View.GONE);
                            statusText.setText(errors.isEmpty()
                                    ? "No native apps found in configured repositories."
                                    : "Failed to load repositories:\n" + TextUtils.join("\n", errors));
                        } else {
                            loadingContainer.setVisibility(View.GONE);
                            listView.setVisibility(View.VISIBLE);
                            if (!errors.isEmpty()) {
                                Toast.makeText(RepoStoreActivity.this,
                                        "Some repos failed: " + errors.get(0),
                                        Toast.LENGTH_SHORT).show();
                            }
                        }
                    }
                });
            }
        }).start();
    }

    private void confirmAndInstall(final RepoApp app) {
        boolean isInstalled = installedIds.contains(app.id);
        String msg = (app.description != null && !app.description.isEmpty() ? app.description + "\n\n" : "")
                + "ID: " + app.id
                + (app.version.isEmpty() ? "" : "\nVersion: " + app.version)
                + "\nRepo: " + app.repoHost;

        new AlertDialog.Builder(this)
                .setTitle(app.title)
                .setMessage(msg)
                .setPositiveButton(isInstalled ? "Reinstall" : "Install", new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        downloadAndInstall(app);
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void downloadAndInstall(final RepoApp app) {
        final ProgressDialog pd = new ProgressDialog(this);
        pd.setTitle(app.title);
        pd.setMessage("Downloading IPK...");
        pd.setCancelable(false);
        pd.show();

        new Thread(new Runnable() {
            @Override
            public void run() {
                File tmp = new File(getCacheDir(), "dl_" + System.currentTimeMillis() + ".ipk");
                try {
                    HttpURLConnection conn = openConnectionFollowingRedirects(app.ipkUrl);
                    final int total = conn.getContentLength();
                    try (InputStream in = new BufferedInputStream(conn.getInputStream(), 65536);
                         FileOutputStream out = new FileOutputStream(tmp)) {
                        byte[] buf = new byte[32768];
                        long downloaded = 0;
                        int n;
                        long lastUpdate = 0;
                        while ((n = in.read(buf)) != -1) {
                            out.write(buf, 0, n);
                            downloaded += n;
                            long now = System.currentTimeMillis();
                            if (now - lastUpdate > 150) {
                                lastUpdate = now;
                                final long dlKb = downloaded / 1024;
                                final long totKb = total > 0 ? total / 1024 : -1;
                                runOnUiThread(new Runnable() {
                                    @Override
                                    public void run() {
                                        pd.setMessage(totKb > 0
                                                ? "Downloading... " + dlKb + " / " + totKb + " KB"
                                                : "Downloading... " + dlKb + " KB");
                                    }
                                });
                            }
                        }
                    }

                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            pd.setMessage("Installing IPK...");
                        }
                    });

                    final IpkInstaller.GameEntry installed;
                    try (FileInputStream fis = new FileInputStream(tmp)) {
                        installed = IpkInstaller.installFromStream(RepoStoreActivity.this, fis);
                    }

                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            pd.dismiss();
                            refreshInstalledIds();
                            adapter.notifyDataSetChanged();
                            Toast.makeText(RepoStoreActivity.this,
                                    "Installed: " + installed.title, Toast.LENGTH_LONG).show();
                        }
                    });
                } catch (final Exception e) {
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            pd.dismiss();
                            new AlertDialog.Builder(RepoStoreActivity.this)
                                    .setTitle("Install failed")
                                    .setMessage(e.getMessage() != null ? e.getMessage() : e.toString())
                                    .setPositiveButton("OK", null)
                                    .show();
                        }
                    });
                } finally {
                    if (tmp.exists()) tmp.delete();
                }
            }
        }).start();
    }

    private static HttpURLConnection openConnectionFollowingRedirects(String urlStr) throws Exception {
        String current = urlStr;
        for (int i = 0; i < 6; i++) {
            HttpURLConnection conn = (HttpURLConnection) new URL(current).openConnection();
            conn.setInstanceFollowRedirects(false);
            conn.setConnectTimeout(15000);
            conn.setReadTimeout(30000);
            conn.setRequestProperty("User-Agent", "webOS-IPK-Launcher/1.0");
            int code = conn.getResponseCode();
            if (code == HttpURLConnection.HTTP_MOVED_TEMP
                    || code == HttpURLConnection.HTTP_MOVED_PERM
                    || code == HttpURLConnection.HTTP_SEE_OTHER
                    || code == 307 || code == 308) {
                String loc = conn.getHeaderField("Location");
                conn.disconnect();
                if (loc == null) throw new Exception("Redirect without Location header");
                current = new URL(new URL(current), loc).toString();
                continue;
            }
            if (code < 200 || code >= 300) {
                conn.disconnect();
                throw new Exception("HTTP " + code + " from " + current);
            }
            return conn;
        }
        throw new Exception("Too many redirects");
    }

    private static String fetchString(String urlStr) throws Exception {
        HttpURLConnection conn = openConnectionFollowingRedirects(urlStr);
        try (InputStream in = new BufferedInputStream(conn.getInputStream(), 32768);
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) != -1) {
                out.write(buf, 0, n);
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        } finally {
            conn.disconnect();
        }
    }

    private void loadIconAsync(final String iconUri) {
        if (iconUri == null || iconUri.isEmpty()) return;
        synchronized (iconCache) {
            if (iconCache.containsKey(iconUri) || iconLoading.contains(iconUri)) return;
            iconLoading.add(iconUri);
        }
        new Thread(new Runnable() {
            @Override
            public void run() {
                Bitmap bmp = null;
                try {
                    HttpURLConnection conn = openConnectionFollowingRedirects(iconUri);
                    try (InputStream in = new BufferedInputStream(conn.getInputStream())) {
                        bmp = BitmapFactory.decodeStream(in);
                    } finally {
                        conn.disconnect();
                    }
                } catch (Exception ignored) {
                }
                synchronized (iconCache) {
                    iconLoading.remove(iconUri);
                    if (bmp != null) {
                        iconCache.put(iconUri, bmp);
                    }
                }
                if (bmp != null) {
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            adapter.notifyDataSetChanged();
                        }
                    });
                }
            }
        }).start();
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private class RepoAdapter extends BaseAdapter {
        @Override
        public int getCount() {
            return apps.size();
        }

        @Override
        public Object getItem(int position) {
            return apps.get(position);
        }

        @Override
        public long getItemId(int position) {
            return position;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            LinearLayout row;
            ImageView iconView;
            TextView titleView;
            TextView subView;

            if (convertView instanceof LinearLayout) {
                row = (LinearLayout) convertView;
                iconView = (ImageView) row.getChildAt(0);
                LinearLayout textCol = (LinearLayout) row.getChildAt(1);
                titleView = (TextView) textCol.getChildAt(0);
                subView = (TextView) textCol.getChildAt(1);
            } else {
                row = new LinearLayout(RepoStoreActivity.this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                int p = dp(12);
                row.setPadding(p, p, p, p);

                iconView = new ImageView(RepoStoreActivity.this);
                int iconSize = dp(52);
                LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(iconSize, iconSize);
                ilp.rightMargin = dp(14);
                iconView.setLayoutParams(ilp);
                iconView.setScaleType(ImageView.ScaleType.FIT_CENTER);

                LinearLayout textCol = new LinearLayout(RepoStoreActivity.this);
                textCol.setOrientation(LinearLayout.VERTICAL);
                textCol.setLayoutParams(new LinearLayout.LayoutParams(
                        0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

                titleView = new TextView(RepoStoreActivity.this);
                titleView.setTextSize(17f);

                subView = new TextView(RepoStoreActivity.this);
                subView.setTextSize(13f);
                subView.setAlpha(0.75f);
                subView.setMaxLines(2);
                subView.setEllipsize(TextUtils.TruncateAt.END);

                textCol.addView(titleView);
                textCol.addView(subView);
                row.addView(iconView);
                row.addView(textCol);
            }

            RepoApp app = apps.get(position);
            boolean isInstalled = installedIds.contains(app.id);
            String titleStr = app.title
                    + (app.version.isEmpty() ? "" : "  v" + app.version)
                    + (isInstalled ? "  [Installed]" : "");
            titleView.setText(titleStr);
            subView.setText((app.description != null && !app.description.isEmpty())
                    ? app.description
                    : (app.id + " (" + app.repoHost + ")"));

            Bitmap bmp;
            synchronized (iconCache) {
                bmp = iconCache.get(app.iconUri);
            }
            if (bmp != null) {
                iconView.setImageBitmap(bmp);
            } else {
                iconView.setImageResource(android.R.drawable.sym_def_app_icon);
                loadIconAsync(app.iconUri);
            }
            return row;
        }
    }
}
