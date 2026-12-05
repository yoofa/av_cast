package io.github.yoofa.cast.avecast;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import io.github.yoofa.cast.miracast.MiracastPeer;
import io.github.yoofa.cast.miracast.MiracastSink;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Application-scoped singleton wrapping {@link MiracastSink}.
 *
 * <p>Shared by {@link MainActivity} (waiting/discovery UI), {@link CastActivity} (full-screen
 * playback), and {@link SettingsActivity} (runtime configuration). All listener callbacks are
 * delivered on the Android main thread.
 *
 * <p>Concurrency invariant: {@code stateLock} only guards quick in-memory snapshots and is NEVER
 * held while calling into native {@link MiracastSink} methods, because native methods synchronously
 * invoke {@link MiracastSink.Listener} callbacks on C++ {@code control_thread_}.
 */
public final class MiracastSinkManager implements MiracastSink.Listener {
  private static final String TAG = "MiracastSinkManager";
  private static final long RECOVERY_DELAY_MS = 1500L;

  public interface Listener {
    default void onStateChanged(@NonNull String state) {}

    default void onPeersChanged(@NonNull List<MiracastPeer> peers) {}

    default void onParametersNegotiated(@NonNull String summary) {}

    default void onError(int errorCode, @NonNull String detail) {}
  }

  private static final MiracastSinkManager INSTANCE = new MiracastSinkManager();

  private final Handler mainHandler = new Handler(Looper.getMainLooper());
  private final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
  private final Object stateLock = new Object();

  @Nullable private volatile Context appContext;
  @Nullable private volatile CastSettings settings;
  @Nullable private volatile MiracastSink sink;

  private String deviceName = CastSettings.DEFAULT_DEVICE_NAME;
  private int rtpPort = CastSettings.DEFAULT_RTP_PORT;
  private String currentState = "UNINITIALIZED";
  private String parametersSummary = "";
  private String lastErrorDetail = "";
  private List<MiracastPeer> peers = Collections.emptyList();
  @Nullable private Surface currentSurface;
  private volatile boolean listeningDesired;

  private final Runnable recoveryRunnable = this::recoverToListeningIfNeeded;

  private MiracastSinkManager() {}

  @NonNull
  public static MiracastSinkManager getInstance() {
    return INSTANCE;
  }

  public void init(@NonNull Context context) {
    final String initName;
    final int initPort;
    final boolean initFreerun;
    synchronized (stateLock) {
      if (appContext != null) {
        return;
      }
      appContext = context.getApplicationContext();
      CastSettings loaded = new CastSettings(appContext);
      settings = loaded;
      deviceName = loaded.getDeviceName();
      rtpPort = loaded.getRtpPort();
      initName = deviceName;
      initPort = rtpPort;
      initFreerun = loaded.isFreerun();
    }

    createAndInitSink(initName, initPort, initFreerun);

    if (hasWifiDirectPermissions() && isAutoListenEnabled()) {
      ensureListening();
    }
  }

  public boolean hasWifiDirectPermissions() {
    Context ctx = appContext;
    if (ctx == null) {
      return false;
    }
    if (Build.VERSION.SDK_INT >= 33) {
      return ctx.checkSelfPermission(Manifest.permission.NEARBY_WIFI_DEVICES)
          == PackageManager.PERMISSION_GRANTED;
    }
    return ctx.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
        == PackageManager.PERMISSION_GRANTED;
  }

  public boolean isAutoListenEnabled() {
    CastSettings s = settings;
    return s != null && s.isAutoListen();
  }

  public void addListener(@NonNull Listener listener) {
    listeners.addIfAbsent(listener);
    final String stateSnapshot;
    final List<MiracastPeer> peersSnapshot;
    final String paramsSnapshot;
    synchronized (stateLock) {
      stateSnapshot = currentState;
      peersSnapshot = new ArrayList<>(peers);
      paramsSnapshot = parametersSummary;
    }
    mainHandler.post(
        () -> {
          if (listeners.contains(listener)) {
            listener.onStateChanged(stateSnapshot);
            listener.onPeersChanged(peersSnapshot);
            if (!paramsSnapshot.isEmpty()) {
              listener.onParametersNegotiated(paramsSnapshot);
            }
          }
        });
  }

  public void removeListener(@NonNull Listener listener) {
    listeners.remove(listener);
  }

  @NonNull
  public String getCurrentState() {
    synchronized (stateLock) {
      return currentState;
    }
  }

  @NonNull
  public String getDeviceName() {
    synchronized (stateLock) {
      return deviceName;
    }
  }

  @NonNull
  public String getParametersSummary() {
    synchronized (stateLock) {
      return parametersSummary;
    }
  }

  @NonNull
  public String getLastErrorDetail() {
    synchronized (stateLock) {
      return lastErrorDetail;
    }
  }

  public boolean isSessionActiveState(@NonNull String state) {
    return "STREAMING".equals(state) || "PAUSED".equals(state);
  }

  public boolean isListeningOrActive(@NonNull String state) {
    return "DISCOVERING".equals(state)
        || "P2P_CONNECTING".equals(state)
        || "RTSP_NEGOTIATING".equals(state)
        || "STREAMING".equals(state)
        || "PAUSED".equals(state)
        || "DISCONNECTING".equals(state);
  }

  public int startListening() {
    if (!hasWifiDirectPermissions()) {
      return -1;
    }
    listeningDesired = true;
    MiracastSink active = ensureSinkCreated();
    if (active == null) {
      return -1;
    }
    int res = active.start();
    Log.i(TAG, "startListening: start() -> " + res);
    return res;
  }

  public int stopListening() {
    listeningDesired = false;
    mainHandler.removeCallbacks(recoveryRunnable);
    MiracastSink active = sink;
    if (active == null) {
      return 0;
    }
    synchronized (stateLock) {
      currentSurface = null;
    }
    active.setSurface(null);
    int res = active.stop();
    Log.i(TAG, "stopListening: stop() -> " + res);
    return res;
  }

  public int ensureListening() {
    if (!hasWifiDirectPermissions()) {
      return -1;
    }
    listeningDesired = true;
    MiracastSink active = ensureSinkCreated();
    if (active == null) {
      return -1;
    }
    String state = getCurrentState();
    if ("IDLE".equals(state) || "ERROR".equals(state)) {
      int res = active.start();
      Log.i(TAG, "ensureListening: start() -> " + res);
      return res;
    }
    return 0;
  }

  public void reconfigure(@NonNull String newDeviceName, int newRtpPort) {
    MiracastSink oldSink;
    boolean freerun;
    boolean resumeListen = listeningDesired || isAutoListenEnabled();
    synchronized (stateLock) {
      if (newDeviceName.equals(deviceName) && newRtpPort == rtpPort) {
        return;
      }
      deviceName = newDeviceName;
      rtpPort = newRtpPort;
      oldSink = sink;
      sink = null;
      currentSurface = null;
      currentState = "UNINITIALIZED";
      parametersSummary = "";
      peers = Collections.emptyList();
      CastSettings s = settings;
      freerun = s == null || s.isFreerun();
    }

    if (oldSink != null) {
      oldSink.setSurface(null);
      oldSink.shutdown();
    }

    createAndInitSink(newDeviceName, newRtpPort, freerun);

    if (resumeListen && hasWifiDirectPermissions()) {
      startListening();
    }
  }

  public void setFreerun(boolean freerun) {
    MiracastSink active = sink;
    if (active != null) {
      active.setFreerun(freerun);
    }
  }

  public void setSurface(@Nullable Surface surface) {
    synchronized (stateLock) {
      if (currentSurface == surface) {
        return;
      }
      currentSurface = surface;
    }
    MiracastSink active = sink;
    if (active != null) {
      active.setSurface(surface);
    }
  }

  public int connect(@NonNull String peerAddress) {
    MiracastSink active = sink;
    return active != null ? active.connect(peerAddress) : -1;
  }

  public int startSessionDirect(@NonNull String peerIp, int rtspPort) {
    MiracastSink active = ensureSinkCreated();
    return active != null ? active.startSessionDirect(peerIp, rtspPort) : -1;
  }

  public int requestIdr() {
    MiracastSink active = sink;
    return active != null ? active.requestIdr() : -1;
  }

  public int disconnect() {
    MiracastSink active = sink;
    return active != null ? active.disconnect() : -1;
  }

  @NonNull
  public String getStatsSummary() {
    MiracastSink active = sink;
    return active != null ? active.getStatsSummary() : "uninitialized";
  }

  @Nullable
  private MiracastSink ensureSinkCreated() {
    MiracastSink active = sink;
    if (active != null) {
      return active;
    }
    final String name;
    final int port;
    final boolean freerun;
    synchronized (stateLock) {
      if (sink != null) {
        return sink;
      }
      name = deviceName;
      port = rtpPort;
      CastSettings s = settings;
      freerun = s == null || s.isFreerun();
    }
    return createAndInitSink(name, port, freerun);
  }

  private MiracastSink createAndInitSink(
      @NonNull String name, int port, boolean freerun) {
    MiracastSink instance = new MiracastSink(this);
    instance.setFreerun(freerun);
    sink = instance;
    // IMPORTANT: Must NOT hold stateLock here; initialize() synchronously emits
    // onStateChanged("IDLE") on C++ control_thread_.
    int res = instance.initialize(name, port);
    Log.i(TAG, "MiracastSink.initialize(name=" + name + ", port=" + port + ") -> " + res);
    return instance;
  }

  private void recoverToListeningIfNeeded() {
    if (!listeningDesired || !hasWifiDirectPermissions()) {
      return;
    }
    String state = getCurrentState();
    if ("IDLE".equals(state) || "ERROR".equals(state)) {
      Log.i(TAG, "Recovering MiracastSink from state=" + state + " back to DISCOVERING");
      ensureListening();
    }
  }

  @Override
  public void onStateChanged(@NonNull String state) {
    synchronized (stateLock) {
      currentState = state;
      if ("DISCOVERING".equals(state) || "IDLE".equals(state)) {
        parametersSummary = "";
      }
      if ("STREAMING".equals(state) || "DISCOVERING".equals(state)) {
        lastErrorDetail = "";
      }
    }

    mainHandler.removeCallbacks(recoveryRunnable);
    if ("ERROR".equals(state) || "IDLE".equals(state)) {
      mainHandler.postDelayed(recoveryRunnable, RECOVERY_DELAY_MS);
    }

    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onStateChanged(state);
          }
        });
  }

  @Override
  public void onPeersChanged(@NonNull List<MiracastPeer> newPeers) {
    List<MiracastPeer> copy = new ArrayList<>(newPeers);
    synchronized (stateLock) {
      peers = copy;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onPeersChanged(copy);
          }
        });
  }

  @Override
  public void onParametersNegotiated(@NonNull String summary) {
    synchronized (stateLock) {
      parametersSummary = summary;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onParametersNegotiated(summary);
          }
        });
  }

  @Override
  public void onError(int errorCode, @NonNull String detail) {
    synchronized (stateLock) {
      lastErrorDetail = detail;
    }
    mainHandler.removeCallbacks(recoveryRunnable);
    mainHandler.postDelayed(recoveryRunnable, RECOVERY_DELAY_MS);

    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onError(errorCode, detail);
          }
        });
  }
}
