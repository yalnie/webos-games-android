package io.github.yalnie.weboswrapper;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MenuItem;
import android.view.View;
import android.view.ViewGroup;
import android.widget.CompoundButton;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;

public class SettingsActivity extends Activity {
    public static final String PREFS_NAME = "app_settings";
    public static final String KEY_ENABLE_TOUCH = "enable_touch";
    public static final String KEY_FPS_LIMIT = "fps_limit";

    private static final String[] FPS_LABELS = new String[] { "30 FPS", "60 FPS", "Match screen" };
    private static final int[] FPS_VALUES = new int[] { 30, 60, 0 };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        if (getActionBar() != null) {
            getActionBar().setDisplayHomeAsUpEnabled(true);
            getActionBar().setTitle("Settings");
        }

        final SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setFitsSystemWindows(true);
        root.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));

        // 1. Enable touch toggle
        LinearLayout touchRow = createRow();
        ImageView icon = new ImageView(this);
        icon.setImageResource(R.drawable.ic_baseline_touch_app);
        int iconSize = dp(24);
        LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(iconSize, iconSize);
        ilp.rightMargin = dp(16);
        icon.setLayoutParams(ilp);

        LinearLayout touchTextCol = new LinearLayout(this);
        touchTextCol.setOrientation(LinearLayout.VERTICAL);
        touchTextCol.setLayoutParams(new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        TextView touchTitle = new TextView(this);
        touchTitle.setText("Enable touch");
        touchTitle.setTextSize(16f);

        TextView touchSub = new TextView(this);
        touchSub.setText("Forward touchscreen taps as mouse input");
        touchSub.setTextSize(13f);
        touchSub.setAlpha(0.75f);

        touchTextCol.addView(touchTitle);
        touchTextCol.addView(touchSub);

        final Switch toggle = new Switch(this);
        toggle.setChecked(prefs.getBoolean(KEY_ENABLE_TOUCH, false));
        toggle.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                prefs.edit().putBoolean(KEY_ENABLE_TOUCH, isChecked).apply();
            }
        });

        touchRow.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                toggle.setChecked(!toggle.isChecked());
            }
        });

        touchRow.addView(icon);
        touchRow.addView(touchTextCol);
        touchRow.addView(toggle);
        root.addView(touchRow);

        // Divider
        View divider = new View(this);
        divider.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 1));
        divider.setBackgroundColor(0x22FFFFFF);
        root.addView(divider);

        // 2. FPS limit selector
        LinearLayout fpsRow = createRow();
        LinearLayout fpsTextCol = new LinearLayout(this);
        fpsTextCol.setOrientation(LinearLayout.VERTICAL);
        fpsTextCol.setLayoutParams(new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        TextView fpsTitle = new TextView(this);
        fpsTitle.setText("FPS limit");
        fpsTitle.setTextSize(16f);

        final TextView fpsSub = new TextView(this);
        fpsSub.setText(fpsLabelFor(prefs.getInt(KEY_FPS_LIMIT, 0)));
        fpsSub.setTextSize(13f);
        fpsSub.setAlpha(0.75f);

        fpsTextCol.addView(fpsTitle);
        fpsTextCol.addView(fpsSub);
        fpsRow.addView(fpsTextCol);

        fpsRow.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                int current = prefs.getInt(KEY_FPS_LIMIT, 0);
                int checked = 2;
                for (int i = 0; i < FPS_VALUES.length; i++) {
                    if (FPS_VALUES[i] == current) {
                        checked = i;
                        break;
                    }
                }
                new AlertDialog.Builder(SettingsActivity.this)
                        .setTitle("FPS limit")
                        .setSingleChoiceItems(FPS_LABELS, checked, new DialogInterface.OnClickListener() {
                            @Override
                            public void onClick(DialogInterface dialog, int which) {
                                int val = FPS_VALUES[which];
                                prefs.edit().putInt(KEY_FPS_LIMIT, val).apply();
                                fpsSub.setText(FPS_LABELS[which]);
                                dialog.dismiss();
                            }
                        })
                        .setNegativeButton("Cancel", null)
                        .show();
            }
        });

        root.addView(fpsRow);
        setContentView(root);
    }

    private LinearLayout createRow() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        int pad = dp(16);
        row.setPadding(pad, pad, pad, pad);
        TypedValue tv = new TypedValue();
        if (getTheme().resolveAttribute(android.R.attr.selectableItemBackground, tv, true)) {
            row.setBackgroundResource(tv.resourceId);
        }
        row.setClickable(true);
        row.setFocusable(true);
        return row;
    }

    private String fpsLabelFor(int val) {
        for (int i = 0; i < FPS_VALUES.length; i++) {
            if (FPS_VALUES[i] == val) return FPS_LABELS[i];
        }
        return "Match screen";
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        if (item.getItemId() == android.R.id.home) {
            finish();
            return true;
        }
        return super.onOptionsItemSelected(item);
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
