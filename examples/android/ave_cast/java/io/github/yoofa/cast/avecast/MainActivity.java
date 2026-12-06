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
import com.google.android.material.materialswitch.MaterialSwitch;
import com.google.android.material.navigation.NavigationBarView;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import io.github.yoofa.cast.miracast.MiracastPeer;
import java.util.ArrayList;
import java.util.List;

/**
 * Main AVE Cast shell with a left navigation rail (Miracast, AirPlay, Settings).
 *
 * <p>Displays either the Miracast Sink or AirPlay Receiver control card depending on the selected
 * rail item, and transitions automatically to {@link CastActivity} once either protocol starts a
 * streaming session.
 */
public class MainActivity extends AppCompatActivity {
  private static final int PERMISSION_REQUEST_CODE = 3001;
  private static final int TAB_MIRACAST = 0;
  private static final int TAB_AIRPLAY = 1;

  private NavigationBarView navigation;
  private TextView tvHeaderTitle;
  private TextView tvHeaderSubtitle;
  private TextView tvStateBadge;
  private TextView tvDeviceName;
  private TextView tvStatusHeadline;
  private TextView tvStatusHint;
  private TextView tvLastError;
  private ImageView ivStatusIcon;
  private LinearProgressIndicator progressConnecting;
  private View permissionBanner;
  private MaterialSwitch switchAirPlayListen;
  private MaterialButton btnOpenCast;
  private MaterialButton btnToggleListen;
  private MaterialButton btnDirectConnect;
  private MaterialButton btnAirPlayDisconnect;
  private View peersSection;
  private LinearLayout peersContainer;

  private int activeTab = TAB_MIRACAST;
  private boolean resumed;
  private boolean launchingCastActivity;
  private boolean miracastLaunchedForCurrentSession;
  private boolean airplayLaunchedForCurrentSession;
  private boolean pendingStartListenAfterPermission;
  private boolean updatingAirPlaySwitch;
  private List<MiracastPeer> cachedPeers = new ArrayList<>();

  private final MiracastSinkManager.Listener miracastListener =
      new MiracastSinkManager.Listener() {
        @Override
        public void onStateChanged(@NonNull String state) {
          if (activeTab == TAB_MIRACAST) {
            renderMiracastState(state);
          }
          if ("RTSP_NEGOTIATING".equals(state) || "STREAMING".equals(state)) {
            if (resumed && !miracastLaunchedForCurrentSession) {
              miracastLaunchedForCurrentSession = true;
              launchCastActivity(CastActivity.MODE_MIRACAST);
            }
          } else if (!"PAUSED".equals(state)) {
            miracastLaunchedForCurrentSession = false;
          }
        }

        @Override
        public void onPeersChanged(@NonNull List<MiracastPeer> peers) {
          cachedPeers = new ArrayList<>(peers);
          if (activeTab == TAB_MIRACAST) {
            renderPeers(cachedPeers);
          }
        }

        @Override
        public void onError(int errorCode, @NonNull String detail) {
          if (activeTab == TAB_MIRACAST && !detail.isEmpty()) {
            tvLastError.setText(detail + " (" + errorCode + ")");
            tvLastError.setVisibility(View.VISIBLE);
          }
        }
      };

  private final AirPlaySinkManager.Listener airplayListener =
      new AirPlaySinkManager.Listener() {
        @Override
        public void onStateChanged(@NonNull String state) {
          if (activeTab == TAB_AIRPLAY) {
            renderAirPlayState(state);
          }
          if ("NEGOTIATING".equals(state) || "STREAMING".equals(state)) {
            if (resumed && !airplayLaunchedForCurrentSession) {
              airplayLaunchedForCurrentSession = true;
              launchCastActivity(CastActivity.MODE_AIRPLAY);
            }
          } else if (!"PAUSED".equals(state)) {
            airplayLaunchedForCurrentSession = false;
          }
        }

        @Override
        public void onClientChanged(@NonNull String clientSummary) {
          if (activeTab == TAB_AIRPLAY) {
            renderAirPlayState(AirPlaySinkManager.getInstance().getCurrentState());
          }
        }

        @Override
        public void onError(int errorCode, @NonNull String detail) {
          if (activeTab == TAB_AIRPLAY && !detail.isEmpty()) {
            tvLastError.setText(detail + " (" + errorCode + ")");
            tvLastError.setVisibility(View.VISIBLE);
          }
        }
      };

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    setContentView(R.layout.activity_main);

    navigation = findViewById(R.id.mainNavigation);
    tvHeaderTitle = findViewById(R.id.tvHeaderTitle);
    tvHeaderSubtitle = findViewById(R.id.tvHeaderSubtitle);
    tvStateBadge = findViewById(R.id.tvStateBadge);
    tvDeviceName = findViewById(R.id.tvDeviceName);
    tvStatusHeadline = findViewById(R.id.tvStatusHeadline);
    tvStatusHint = findViewById(R.id.tvStatusHint);
    tvLastError = findViewById(R.id.tvLastError);
    ivStatusIcon = findViewById(R.id.ivStatusIcon);
    progressConnecting = findViewById(R.id.progressConnecting);
    permissionBanner = findViewById(R.id.permissionBanner);
    switchAirPlayListen = findViewById(R.id.switchAirPlayListen);
    btnOpenCast = findViewById(R.id.btnOpenCast);
    btnToggleListen = findViewById(R.id.btnToggleListen);
    btnDirectConnect = findViewById(R.id.btnDirectConnect);
    btnAirPlayDisconnect = findViewById(R.id.btnAirPlayDisconnect);
    peersSection = findViewById(R.id.peersSection);
    peersContainer = findViewById(R.id.peersContainer);

    setupNavigation();

    findViewById(R.id.btnGrantPermission).setOnClickListener(v -> requestWifiDirectPermissions());
    btnToggleListen.setOnClickListener(v -> toggleMiracastListen());
    btnDirectConnect.setOnClickListener(v -> showDirectConnectDialog());
    btnAirPlayDisconnect.setOnClickListener(v -> AirPlaySinkManager.getInstance().disconnect());
    btnOpenCast.setOnClickListener(
        v ->
            launchCastActivity(
                activeTab == TAB_AIRPLAY
                    ? CastActivity.MODE_AIRPLAY
                    : CastActivity.MODE_MIRACAST));

    switchAirPlayListen.setOnCheckedChangeListener(
        (buttonView, isChecked) -> {
          if (updatingAirPlaySwitch) {
            return;
          }
          if (isChecked) {
            AirPlaySinkManager.getInstance().startListening();
          } else {
            AirPlaySinkManager.getInstance().stopListening();
          }
        });

    requestWifiDirectPermissionsIfNeeded();
  }

  @Override
  protected void onStart() {
    super.onStart();
    MiracastSinkManager.getInstance().addListener(miracastListener);
    AirPlaySinkManager.getInstance().addListener(airplayListener);
  }

  @Override
  protected void onResume() {
    super.onResume();
    resumed = true;
    launchingCastActivity = false;
    navigation
        .getMenu()
        .findItem(activeTab == TAB_AIRPLAY ? R.id.navAirPlay : R.id.navMiracast)
        .setChecked(true);

    // Ensure only the active protocol tab can listen at a time.
    if (activeTab == TAB_AIRPLAY) {
      MiracastSinkManager.getInstance().stopListening();
      AirPlaySinkManager airplay = AirPlaySinkManager.getInstance();
      if (airplay.isAutoListenEnabled()) {
        airplay.ensureListening();
      }
    } else {
      AirPlaySinkManager.getInstance().stopListening();
      MiracastSinkManager miracast = MiracastSinkManager.getInstance();
      if (miracast.hasWifiDirectPermissions() && miracast.isAutoListenEnabled()) {
        miracast.ensureListening();
      }
    }
    renderActiveTab();
  }

  @Override
  protected void onPause() {
    resumed = false;
    super.onPause();
  }

  @Override
  protected void onStop() {
    MiracastSinkManager.getInstance().removeListener(miracastListener);
    AirPlaySinkManager.getInstance().removeListener(airplayListener);
    // Stop both listeners whenever leaving MainActivity (e.g. Home/desktop,
    // task switch, Settings), except when handing off to CastActivity for an
    // active streaming session.
    if (!isChangingConfigurations() && !launchingCastActivity) {
      pendingStartListenAfterPermission = false;
      miracastLaunchedForCurrentSession = false;
      airplayLaunchedForCurrentSession = false;
      MiracastSinkManager.getInstance().stopListening();
      AirPlaySinkManager.getInstance().stopListening();
    }
    super.onStop();
  }

  private void setupNavigation() {
    navigation.setSelectedItemId(R.id.navMiracast);
    navigation.setOnItemSelectedListener(
        item -> {
          int id = item.getItemId();
          if (id == R.id.navSettings) {
            startActivity(new Intent(this, SettingsActivity.class));
            return false;
          }
          if (id == R.id.navAirPlay) {
            if (activeTab != TAB_AIRPLAY) {
              activeTab = TAB_AIRPLAY;
              pendingStartListenAfterPermission = false;
              MiracastSinkManager.getInstance().stopListening();
              AirPlaySinkManager airplay = AirPlaySinkManager.getInstance();
              if (airplay.isAutoListenEnabled()) {
                airplay.ensureListening();
              }
            }
            renderActiveTab();
            return true;
          }
          if (activeTab != TAB_MIRACAST) {
            activeTab = TAB_MIRACAST;
            AirPlaySinkManager.getInstance().stopListening();
            MiracastSinkManager miracast = MiracastSinkManager.getInstance();
            if (miracast.hasWifiDirectPermissions() && miracast.isAutoListenEnabled()) {
              miracast.ensureListening();
            }
          }
          renderActiveTab();
          return true;
        });
  }

  private void renderActiveTab() {
    if (activeTab == TAB_AIRPLAY) {
      tvHeaderTitle.setText(R.string.airplay_title);
      tvHeaderSubtitle.setText(R.string.airplay_subtitle);
      permissionBanner.setVisibility(View.GONE);
      peersSection.setVisibility(View.GONE);
      btnToggleListen.setVisibility(View.GONE);
      btnDirectConnect.setVisibility(View.GONE);
      switchAirPlayListen.setVisibility(View.VISIBLE);
      renderAirPlayState(AirPlaySinkManager.getInstance().getCurrentState());
    } else {
      tvHeaderTitle.setText(R.string.miracast_title);
      tvHeaderSubtitle.setText(R.string.miracast_subtitle);
      switchAirPlayListen.setVisibility(View.GONE);
      btnAirPlayDisconnect.setVisibility(View.GONE);
      btnToggleListen.setVisibility(View.VISIBLE);
      btnDirectConnect.setVisibility(View.VISIBLE);
      updatePermissionBanner();
      renderPeers(cachedPeers);
      renderMiracastState(MiracastSinkManager.getInstance().getCurrentState());
    }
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
    if (activeTab != TAB_MIRACAST) {
      permissionBanner.setVisibility(View.GONE);
      return;
    }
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

  private void renderPeers(@NonNull List<MiracastPeer> peers) {
    peersContainer.removeAllViews();
    List<MiracastPeer> wfdSources = new ArrayList<>();
    for (MiracastPeer peer : peers) {
      if (peer.isWfdSource || peer.hasWfd) {
        wfdSources.add(peer);
      }
    }
    if (wfdSources.isEmpty() || activeTab != TAB_MIRACAST) {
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

  private void renderMiracastState(@NonNull String state) {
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

  private void renderAirPlayState(@NonNull String state) {
    AirPlaySinkManager manager = AirPlaySinkManager.getInstance();
    tvStateBadge.setText(state);
    tvDeviceName.setText(manager.getDeviceName());

    boolean busy = "PAIRING".equals(state) || "NEGOTIATING".equals(state);
    boolean streaming = manager.isSessionActiveState(state);
    boolean listening = manager.isListeningOrActive(state);

    updatingAirPlaySwitch = true;
    switchAirPlayListen.setChecked(listening);
    updatingAirPlaySwitch = false;

    progressConnecting.setVisibility(busy ? View.VISIBLE : View.GONE);
    btnOpenCast.setVisibility(streaming ? View.VISIBLE : View.GONE);
    btnAirPlayDisconnect.setVisibility(streaming || busy ? View.VISIBLE : View.GONE);

    if ("ADVERTISING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_ready));
      ivStatusIcon.setImageResource(R.drawable.ic_airplay);
      tvStatusHeadline.setText(R.string.airplay_waiting_title);
      tvStatusHint.setText(
          getString(R.string.airplay_waiting_hint) + " (Port " + manager.getServerPort() + ")");
      tvLastError.setVisibility(View.GONE);
    } else if ("PAIRING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_busy));
      ivStatusIcon.setImageResource(R.drawable.ic_airplay);
      tvStatusHeadline.setText(R.string.airplay_pairing_title);
      tvStatusHint.setText(R.string.airplay_pairing_hint);
    } else if ("NEGOTIATING".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_busy));
      ivStatusIcon.setImageResource(R.drawable.ic_cast_connected);
      tvStatusHeadline.setText(R.string.airplay_negotiating_title);
      tvStatusHint.setText(R.string.airplay_negotiating_hint);
    } else if (streaming) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_ready));
      ivStatusIcon.setImageResource(R.drawable.ic_cast_connected);
      String client = manager.getClientSummary();
      tvStatusHeadline.setText(
          client.isEmpty() ? getString(R.string.airplay_streaming_title) : client);
      tvStatusHint.setText(R.string.airplay_streaming_hint);
      tvLastError.setVisibility(View.GONE);
    } else if ("ERROR".equals(state)) {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_error));
      ivStatusIcon.setImageResource(R.drawable.ic_airplay);
      tvStatusHeadline.setText(R.string.airplay_error_title);
      tvStatusHint.setText(R.string.airplay_error_hint);
      String err = manager.getLastErrorDetail();
      if (!err.isEmpty()) {
        tvLastError.setText(err);
        tvLastError.setVisibility(View.VISIBLE);
      }
    } else {
      tvStateBadge.setTextColor(ContextCompat.getColor(this, R.color.cast_muted));
      ivStatusIcon.setImageResource(R.drawable.ic_airplay);
      tvStatusHeadline.setText(R.string.airplay_idle_title);
      tvStatusHint.setText(R.string.airplay_idle_hint);
      tvLastError.setVisibility(View.GONE);
    }
  }

  private void toggleMiracastListen() {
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

  private void launchCastActivity(int mode) {
    launchingCastActivity = true;
    Intent intent = new Intent(this, CastActivity.class);
    intent.putExtra(CastActivity.EXTRA_MODE, mode);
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
