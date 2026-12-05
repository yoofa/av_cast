package io.github.yoofa.cast.avecast;

import android.Manifest;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import androidx.annotation.NonNull;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.content.ContextCompat;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.navigation.NavigationBarView;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import io.github.yoofa.cast.miracast.MiracastPeer;
import java.util.ArrayList;
import java.util.List;

/**
 * Main AVE Cast shell with a left navigation rail (Miracast + Settings).
 *
 * <p>Displays the Miracast Sink waiting state by default and transitions automatically to {@link
 * CastActivity} once a Miracast session finishes negotiating and enters streaming playback.
 */
public class MainActivity extends AppCompatActivity implements MiracastSinkManager.Listener {
  private static final int PERMISSION_REQUEST_CODE = 3001;

  private NavigationBarView navigation;
  private TextView tvStateBadge;
  private TextView tvDeviceName;
  private TextView tvStatusHeadline;
  private TextView tvStatusHint;
  private TextView tvLastError;
  private ImageView ivStatusIcon;
  private LinearProgressIndicator progressConnecting;
  private View permissionBanner;
  private MaterialButton btnOpenCast;
  private MaterialButton btnToggleListen;
  private View peersSection;
  private LinearLayout peersContainer;

  private boolean resumed;
  private boolean castLaunchedForCurrentSession;
  private boolean pendingStartListenAfterPermission;

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    setContentView(R.layout.activity_main);

    navigation = findViewById(R.id.mainNavigation);
    tvStateBadge = findViewById(R.id.tvStateBadge);
    tvDeviceName = findViewById(R.id.tvDeviceName);
    tvStatusHeadline = findViewById(R.id.tvStatusHeadline);
    tvStatusHint = findViewById(R.id.tvStatusHint);
    tvLastError = findViewById(R.id.tvLastError);
    ivStatusIcon = findViewById(R.id.ivStatusIcon);
    progressConnecting = findViewById(R.id.progressConnecting);
    permissionBanner = findViewById(R.id.permissionBanner);
    btnOpenCast = findViewById(R.id.btnOpenCast);
    btnToggleListen = findViewById(R.id.btnToggleListen);
    peersSection = findViewById(R.id.peersSection);
    peersContainer = findViewById(R.id.peersContainer);

    setupNavigation();

    findViewById(R.id.btnGrantPermission).setOnClickListener(v -> requestWifiDirectPermissions());
    btnToggleListen.setOnClickListener(v -> toggleListen());
    findViewById(R.id.btnDirectConnect).setOnClickListener(v -> showDirectConnectDialog());
    btnOpenCast.setOnClickListener(v -> launchCastActivity());

    requestWifiDirectPermissionsIfNeeded();
  }

  @Override
  protected void onStart() {
    super.onStart();
    MiracastSinkManager.getInstance().addListener(this);
  }

  @Override
  protected void onResume() {
    super.onResume();
    resumed = true;
    navigation.getMenu().findItem(R.id.navMiracast).setChecked(true);
    tvDeviceName.setText(MiracastSinkManager.getInstance().getDeviceName());
    updatePermissionBanner();

    MiracastSinkManager manager = MiracastSinkManager.getInstance();
    if (manager.hasWifiDirectPermissions() && manager.isAutoListenEnabled()) {
      manager.ensureListening();
    }
    renderState(manager.getCurrentState());
  }

  @Override
  protected void onPause() {
    resumed = false;
    super.onPause();
  }

  @Override
  protected void onStop() {
    MiracastSinkManager.getInstance().removeListener(this);
    super.onStop();
  }

  private void setupNavigation() {
    navigation.setSelectedItemId(R.id.navMiracast);
    navigation.setOnItemSelectedListener(
        item -> {
          if (item.getItemId() == R.id.navSettings) {
            startActivity(new Intent(this, SettingsActivity.class));
            return false;
          }
          return true;
        });
  }

  private void requestWifiDirectPermissionsIfNeeded() {
    if (!MiracastSinkManager.getInstance().hasWifiDirectPermissions()) {
      requestWifiDirectPermissions();
    }
  }

  private void requestWifiDirectPermissions() {
    List<String> needed = new ArrayList<>();
    if (Build.VERSION.SDK_INT >= 33) {
      if (checkSelfPermission(Manifest.permission.NEARBY_WIFI_DEVICES)
          != PackageManager.PERMISSION_GRANTED) {
        needed.add(Manifest.permission.NEARBY_WIFI_DEVICES);
      }
    } else {
      if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
          != PackageManager.PERMISSION_GRANTED) {
        needed.add(Manifest.permission.ACCESS_FINE_LOCATION);
      }
    }
    if (!needed.isEmpty()) {
      requestPermissions(needed.toArray(new String[0]), PERMISSION_REQUEST_CODE);
    }
  }

  private void updatePermissionBanner() {
    boolean granted = MiracastSinkManager.getInstance().hasWifiDirectPermissions();
    permissionBanner.setVisibility(granted ? View.GONE : View.VISIBLE);
  }

  @Override
  public void onRequestPermissionsResult(
      int requestCode, @NonNull String[] permissions, @NonNull int[] grantResults) {
    super.onRequestPermissionsResult(requestCode, permissions, grantResults);
    if (requestCode == PERMISSION_REQUEST_CODE) {
      updatePermissionBanner();
      MiracastSinkManager manager = MiracastSinkManager.getInstance();
      if (manager.hasWifiDirectPermissions()
          && (pendingStartListenAfterPermission || manager.isAutoListenEnabled())) {
        pendingStartListenAfterPermission = false;
        manager.startListening();
      }
    }
  }

  @Override
  public void onStateChanged(@NonNull String state) {
    renderState(state);
    if ("RTSP_NEGOTIATING".equals(state) || "STREAMING".equals(state)) {
      if (resumed && !castLaunchedForCurrentSession) {
        castLaunchedForCurrentSession = true;
        launchCastActivity();
      }
    } else if (!"PAUSED".equals(state)) {
      castLaunchedForCurrentSession = false;
    }
  }

  @Override
  public void onPeersChanged(@NonNull List<MiracastPeer> peers) {
    peersContainer.removeAllViews();
    List<MiracastPeer> wfdSources = new ArrayList<>();
    for (MiracastPeer peer : peers) {
      if (peer.isWfdSource || peer.hasWfd) {
        wfdSources.add(peer);
      }
    }
    if (wfdSources.isEmpty()) {
      peersSection.setVisibility(View.GONE);
      return;
    }

    peersSection.setVisibility(View.VISIBLE);
    LayoutInflater inflater = LayoutInflater.from(this);
    for (MiracastPeer peer : wfdSources) {
      View row = inflater.inflate(R.layout.item_peer, peersContainer, false);
      TextView nameView = row.findViewById(R.id.tvPeerName);
      TextView metaView = row.findViewById(R.id.tvPeerMeta);
      nameView.setText(peer.deviceName.isEmpty() ? peer.deviceAddress : peer.deviceName);
      metaView.setText(peer.deviceAddress + " · RTSP :" + peer.rtspPort);
      row.setOnClickListener(v -> MiracastSinkManager.getInstance().connect(peer.deviceAddress));
      peersContainer.addView(row);
    }
  }

  @Override
  public void onError(int errorCode, @NonNull String detail) {
    if (!detail.isEmpty()) {
      tvLastError.setText(detail + " (" + errorCode + ")");
      tvLastError.setVisibility(View.VISIBLE);
    }
  }

  private void renderState(@NonNull String state) {
    tvStateBadge.setText(state);
    tvDeviceName.setText(MiracastSinkManager.getInstance().getDeviceName());

    boolean busy = "P2P_CONNECTING".equals(state) || "RTSP_NEGOTIATING".equals(state);
    boolean streaming = "STREAMING".equals(state) || "PAUSED".equals(state);
    boolean listening = MiracastSinkManager.getInstance().isListeningOrActive(state);
    progressConnecting.setVisibility(busy ? View.VISIBLE : View.GONE);
    btnOpenCast.setVisibility(streaming ? View.VISIBLE : View.GONE);
    btnToggleListen.setText(listening ? R.string.action_stop_listen : R.string.action_start_listen);
    btnToggleListen.setIconResource(listening ? R.drawable.ic_stop : R.drawable.ic_miracast);

    if ("DISCOVERING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_ready));
      ivStatusIcon.setImageResource(R.drawable.ic_miracast);
      tvStatusHeadline.setText(R.string.miracast_waiting_title);
      tvStatusHint.setText(R.string.miracast_waiting_hint);
      tvLastError.setVisibility(View.GONE);
    } else if ("P2P_CONNECTING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_busy));
      ivStatusIcon.setImageResource(R.drawable.ic_miracast);
      tvStatusHeadline.setText(R.string.miracast_connecting_title);
      tvStatusHint.setText(R.string.miracast_connecting_hint);
    } else if ("RTSP_NEGOTIATING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_busy));
      ivStatusIcon.setImageResource(R.drawable.ic_cast_connected);
      tvStatusHeadline.setText(R.string.miracast_negotiating_title);
      tvStatusHint.setText(R.string.miracast_negotiating_hint);
    } else if (streaming) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_ready));
      ivStatusIcon.setImageResource(R.drawable.ic_cast_connected);
      tvStatusHeadline.setText(R.string.miracast_streaming_title);
      tvStatusHint.setText(R.string.miracast_streaming_hint);
      tvLastError.setVisibility(View.GONE);
    } else if ("ERROR".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_error));
      ivStatusIcon.setImageResource(R.drawable.ic_miracast);
      tvStatusHeadline.setText(R.string.miracast_error_title);
      tvStatusHint.setText(R.string.miracast_error_hint);
      String err = MiracastSinkManager.getInstance().getLastErrorDetail();
      if (!err.isEmpty()) {
        tvLastError.setText(err);
        tvLastError.setVisibility(View.VISIBLE);
      }
    } else {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_muted));
      ivStatusIcon.setImageResource(R.drawable.ic_miracast);
      tvStatusHeadline.setText(R.string.miracast_idle_title);
      tvStatusHint.setText(R.string.miracast_idle_hint);
    }
  }

  private void toggleListen() {
    MiracastSinkManager manager = MiracastSinkManager.getInstance();
    if (manager.isListeningOrActive(manager.getCurrentState())) {
      pendingStartListenAfterPermission = false;
      manager.stopListening();
      return;
    }
    if (!manager.hasWifiDirectPermissions()) {
      pendingStartListenAfterPermission = true;
      requestWifiDirectPermissions();
      return;
    }
    manager.startListening();
  }

  private void launchCastActivity() {
    Intent intent = new Intent(this, CastActivity.class);
    intent.addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
    startActivity(intent);
  }

  private void showDirectConnectDialog() {
    EditText input = new EditText(this);
    input.setHint(R.string.direct_dialog_hint);
    input.setSingleLine(true);
    int pad = (int) (20 * getResources().getDisplayMetrics().density);
    LinearLayout container = new LinearLayout(this);
    container.setPadding(pad, pad / 2, pad, 0);
    container.addView(
        input,
        new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

    new MaterialAlertDialogBuilder(this)
        .setTitle(R.string.direct_dialog_title)
        .setView(container)
        .setPositiveButton(
            R.string.connect,
            (dialog, which) -> {
              String target = input.getText().toString().trim();
              if (target.isEmpty()) {
                return;
              }
              String ip = target;
              int port = 7236;
              int colon = target.lastIndexOf(':');
              if (colon > 0 && colon < target.length() - 1) {
                ip = target.substring(0, colon);
                try {
                  port = Integer.parseInt(target.substring(colon + 1));
                } catch (NumberFormatException ignored) {
                  port = 7236;
                }
              }
              MiracastSinkManager.getInstance().startSessionDirect(ip, port);
            })
        .setNegativeButton(android.R.string.cancel, null)
        .show();
  }
}
