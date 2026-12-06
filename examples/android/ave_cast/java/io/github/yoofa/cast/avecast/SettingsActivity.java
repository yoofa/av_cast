package io.github.yoofa.cast.avecast;

import android.os.Bundle;
import android.text.InputType;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import androidx.appcompat.app.AppCompatActivity;
import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;

/** Standalone Material 3 settings screen for AVE Cast. */
public class SettingsActivity extends AppCompatActivity {
  private CastSettings settings;
  private TextView tvDeviceNameSummary;
  private TextView tvRtpPortSummary;

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    setContentView(R.layout.activity_settings);

    settings = new CastSettings(this);

    MaterialToolbar toolbar = findViewById(R.id.settingsToolbar);
    toolbar.setNavigationOnClickListener(v -> finish());

    tvDeviceNameSummary = findViewById(R.id.tvDeviceNameSummary);
    tvRtpPortSummary = findViewById(R.id.tvRtpPortSummary);
    refreshSummaries();

    findViewById(R.id.rowDeviceName).setOnClickListener(v -> showDeviceNameDialog());
    findViewById(R.id.rowRtpPort).setOnClickListener(v -> showRtpPortDialog());

    MaterialSwitch switchAutoListen = findViewById(R.id.switchAutoListen);
    switchAutoListen.setChecked(settings.isAutoListen());
    switchAutoListen.setOnCheckedChangeListener(
        (buttonView, enabled) -> {
          settings.setAutoListen(enabled);
          if (enabled) {
            MiracastSinkManager.getInstance().ensureListening();
            AirPlaySinkManager.getInstance().ensureListening();
          }
        });

    MaterialSwitch switchFreerun = findViewById(R.id.switchFreerun);
    switchFreerun.setChecked(settings.isFreerun());
    switchFreerun.setOnCheckedChangeListener(
        (buttonView, enabled) -> {
          settings.setFreerun(enabled);
          MiracastSinkManager.getInstance().setFreerun(enabled);
          AirPlaySinkManager.getInstance().setFreerun(enabled);
        });

    MaterialSwitch switchTextureRender = findViewById(R.id.switchTextureRender);
    switchTextureRender.setChecked(settings.isTextureRender());
    switchTextureRender.setOnCheckedChangeListener(
        (buttonView, enabled) -> settings.setTextureRender(enabled));
  }

  private void refreshSummaries() {
    tvDeviceNameSummary.setText(settings.getDeviceName());
    tvRtpPortSummary.setText(String.valueOf(settings.getRtpPort()));
  }

  private void showDeviceNameDialog() {
    EditText input = new EditText(this);
    input.setHint(R.string.settings_device_name_hint);
    input.setSingleLine(true);
    input.setText(settings.getDeviceName());
    input.setSelection(input.getText().length());

    new MaterialAlertDialogBuilder(this)
        .setTitle(R.string.settings_device_name)
        .setView(wrapDialogInput(input))
        .setPositiveButton(
            R.string.save,
            (dialog, which) -> {
              String name = input.getText().toString().trim();
              if (!name.isEmpty()) {
                settings.setDeviceName(name);
                refreshSummaries();
                MiracastSinkManager.getInstance()
                    .reconfigure(settings.getDeviceName(), settings.getRtpPort());
                AirPlaySinkManager.getInstance()
                    .reconfigure(settings.getDeviceName(), settings.getAirPlayPort());
              }
            })
        .setNegativeButton(android.R.string.cancel, null)
        .show();
  }

  private void showRtpPortDialog() {
    EditText input = new EditText(this);
    input.setHint(R.string.settings_rtp_port_hint);
    input.setSingleLine(true);
    input.setInputType(InputType.TYPE_CLASS_NUMBER);
    input.setText(String.valueOf(settings.getRtpPort()));
    input.setSelection(input.getText().length());

    new MaterialAlertDialogBuilder(this)
        .setTitle(R.string.settings_rtp_port)
        .setView(wrapDialogInput(input))
        .setPositiveButton(
            R.string.save,
            (dialog, which) -> {
              String raw = input.getText().toString().trim();
              if (raw.isEmpty()) {
                return;
              }
              try {
                int port = Integer.parseInt(raw);
                if (port >= 0 && port <= 65535) {
                  settings.setRtpPort(port);
                  refreshSummaries();
                  MiracastSinkManager.getInstance()
                      .reconfigure(settings.getDeviceName(), settings.getRtpPort());
                }
              } catch (NumberFormatException ignored) {
                // Keep existing port on malformed input.
              }
            })
        .setNegativeButton(android.R.string.cancel, null)
        .show();
  }

  private LinearLayout wrapDialogInput(EditText input) {
    int pad = (int) (20 * getResources().getDisplayMetrics().density);
    LinearLayout container = new LinearLayout(this);
    container.setPadding(pad, pad / 2, pad, 0);
    container.addView(
        input,
        new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
    return container;
  }
}
