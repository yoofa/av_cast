package io.github.yoofa.cast.avecast;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import io.github.yoofa.cast.airplay.AirPlaySink;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Application-scoped singleton wrapping {@link AirPlaySink}.
 *
 * <p>Shared by {@link MainActivity} (AirPlay tab with listen toggle), {@link CastActivity}
 * (full-screen playback), and {@link SettingsActivity} (device name &amp; playback config). All
 * listener callbacks are delivered on the Android main thread.
 *
 * <p>Concurrency invariant: {@code stateLock} only guards quick in-memory snapshots and is NEVER
 * held while calling into native {@link AirPlaySink} methods.
 */
public final class AirPlaySinkManager implements AirPlaySink.Listener {
  private static final String TAG = "AirPlaySinkManager";

  public interface Listener {
    default void onStateChanged(@NonNull String state) {}

    default void onClientChanged(@NonNull String clientSummary) {}

    default void onVideoFormatChanged(int width, int height, @NonNull String mime) {}

    default void onError(int errorCode, @NonNull String detail) {}
  }

  private static final AirPlaySinkManager INSTANCE = new AirPlaySinkManager();

  private final Handler mainHandler = new Handler(Looper.getMainLooper());
  private final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
  private final Object stateLock = new Object();

  @Nullable private volatile Context appContext;
  @Nullable private volatile CastSettings settings;
  @Nullable private volatile AirPlaySink sink;

  private String deviceName = CastSettings.DEFAULT_DEVICE_NAME;
  private int serverPort = CastSettings.DEFAULT_AIRPLAY_PORT;
  private String currentState = "UNINITIALIZED";
  private String clientSummary = "";
  private String videoFormatSummary = "";
  private int videoWidth;
  private int videoHeight;
  private String lastErrorDetail = "";
  @Nullable private Surface currentSurface;
  private volatile boolean listeningDesired;

  private AirPlaySinkManager() {}

  @NonNull
  public static AirPlaySinkManager getInstance() {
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
      serverPort = loaded.getAirPlayPort();
      initName = deviceName;
      initPort = serverPort;
      initFreerun = loaded.isFreerun();
    }

    createAndInitSink(initName, initPort, initFreerun);

    if (isAutoListenEnabled()) {
      ensureListening();
    }
  }

  public boolean isAutoListenEnabled() {
    CastSettings s = settings;
    return s != null && s.isAutoListen();
  }

  public void addListener(@NonNull Listener listener) {
    listeners.addIfAbsent(listener);
    final String stateSnapshot;
    final String clientSnapshot;
    final int widthSnapshot;
    final int heightSnapshot;
    final String formatSnapshot;
    synchronized (stateLock) {
      stateSnapshot = currentState;
      clientSnapshot = clientSummary;
      widthSnapshot = videoWidth;
      heightSnapshot = videoHeight;
      formatSnapshot = videoFormatSummary;
    }
    mainHandler.post(
        () -> {
          if (listeners.contains(listener)) {
            listener.onStateChanged(stateSnapshot);
            listener.onClientChanged(clientSnapshot);
            if (widthSnapshot > 0 && heightSnapshot > 0) {
              listener.onVideoFormatChanged(widthSnapshot, heightSnapshot, formatSnapshot);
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

  public int getServerPort() {
    AirPlaySink active = sink;
    int bound = active != null ? active.getServerPort() : 0;
    if (bound > 0) {
      return bound;
    }
    synchronized (stateLock) {
      return serverPort;
    }
  }

  @NonNull
  public String getClientSummary() {
    synchronized (stateLock) {
      return clientSummary;
    }
  }

  @NonNull
  public String getVideoFormatSummary() {
    synchronized (stateLock) {
      return videoFormatSummary;
    }
  }

  @NonNull
  public String getParametersSummary() {
    synchronized (stateLock) {
      StringBuilder sb = new StringBuilder();
      if (!clientSummary.isEmpty()) {
        sb.append(clientSummary);
      }
      if (!videoFormatSummary.isEmpty()) {
        if (sb.length() > 0) {
          sb.append(" | ");
        }
        sb.append(videoFormatSummary);
      }
      return sb.toString();
    }
  }

  @NonNull
  public String getLastErrorDetail() {
    synchronized (stateLock) {
      return lastErrorDetail;
    }
  }

  public boolean isListeningOrActive(@NonNull String state) {
    return "ADVERTISING".equals(state)
        || "PAIRING".equals(state)
        || "NEGOTIATING".equals(state)
        || "STREAMING".equals(state)
        || "PAUSED".equals(state)
        || "DISCONNECTING".equals(state);
  }

  public boolean isSessionActiveState(@NonNull String state) {
    return "STREAMING".equals(state) || "PAUSED".equals(state);
  }

  public int startListening() {
    listeningDesired = true;
    AirPlaySink active = ensureSinkCreated();
    if (active == null) {
      return -1;
    }
    int res = active.start();
    Log.i(TAG, "startListening: start() -> " + res);
    return res;
  }

  public int stopListening() {
    listeningDesired = false;
    AirPlaySink active = sink;
    if (active == null) {
      return 0;
    }
    synchronized (stateLock) {
      currentSurface = null;
      clientSummary = "";
      videoFormatSummary = "";
      videoWidth = 0;
      videoHeight = 0;
    }
    active.setSurface(null);
    int res = active.stop();
    Log.i(TAG, "stopListening: stop() -> " + res);
    return res;
  }

  public int ensureListening() {
    listeningDesired = true;
    AirPlaySink active = ensureSinkCreated();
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

  public void reconfigure(@NonNull String newDeviceName, int newServerPort) {
    AirPlaySink oldSink;
    boolean freerun;
    boolean resumeListen = listeningDesired || isAutoListenEnabled();
    synchronized (stateLock) {
      if (newDeviceName.equals(deviceName) && newServerPort == serverPort) {
        return;
      }
      deviceName = newDeviceName;
      serverPort = newServerPort;
      oldSink = sink;
      sink = null;
      currentSurface = null;
      currentState = "UNINITIALIZED";
      clientSummary = "";
      videoFormatSummary = "";
      videoWidth = 0;
      videoHeight = 0;
      CastSettings s = settings;
      freerun = s == null || s.isFreerun();
    }

    if (oldSink != null) {
      oldSink.setSurface(null);
      oldSink.shutdown();
    }

    createAndInitSink(newDeviceName, newServerPort, freerun);

    if (resumeListen) {
      startListening();
    }
  }

  public void setFreerun(boolean freerun) {
    AirPlaySink active = sink;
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
    AirPlaySink active = sink;
    if (active != null) {
      active.setSurface(surface);
    }
  }

  public int disconnect() {
    AirPlaySink active = sink;
    return active != null ? active.disconnect() : -1;
  }

  @NonNull
  public String getStatsSummary() {
    AirPlaySink active = sink;
    return active != null ? active.getStatsSummary() : "uninitialized";
  }

  @Nullable
  private AirPlaySink ensureSinkCreated() {
    AirPlaySink active = sink;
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
      port = serverPort;
      CastSettings s = settings;
      freerun = s == null || s.isFreerun();
    }
    return createAndInitSink(name, port, freerun);
  }

  private AirPlaySink createAndInitSink(@NonNull String name, int port, boolean freerun) {
    AirPlaySink instance = new AirPlaySink(this);
    instance.setFreerun(freerun);
    sink = instance;
    int res = instance.initialize(name, port, /* supportHevc= */ false);
    Log.i(TAG, "AirPlaySink.initialize(name=" + name + ", port=" + port + ") -> " + res);
    return instance;
  }

  @Override
  public void onStateChanged(@NonNull String state) {
    synchronized (stateLock) {
      currentState = state;
      if ("ADVERTISING".equals(state) || "IDLE".equals(state)) {
        clientSummary = "";
        videoFormatSummary = "";
        videoWidth = 0;
        videoHeight = 0;
      }
      if ("STREAMING".equals(state) || "ADVERTISING".equals(state)) {
        lastErrorDetail = "";
      }
    }

    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onStateChanged(state);
          }
        });
  }

  @Override
  public void onClientConnected(@NonNull String name, @NonNull String model, @NonNull String ip) {
    String summary = !name.isEmpty() ? name : (!model.isEmpty() ? model : ip);
    synchronized (stateLock) {
      clientSummary = summary;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onClientChanged(summary);
          }
        });
  }

  @Override
  public void onClientDisconnected(@NonNull String name, @NonNull String ip) {
    synchronized (stateLock) {
      clientSummary = "";
      videoFormatSummary = "";
      videoWidth = 0;
      videoHeight = 0;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onClientChanged("");
          }
        });
  }

  @Override
  public void onVideoFormatChanged(int width, int height, @NonNull String mime) {
    String fmt =
        (width > 0 && height > 0)
            ? (width + "x" + height + (mime.isEmpty() ? "" : " " + mime))
            : mime;
    synchronized (stateLock) {
      videoWidth = width;
      videoHeight = height;
      videoFormatSummary = fmt;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onVideoFormatChanged(width, height, mime);
          }
        });
  }

  @Override
  public void onAudioVolumeChanged(float volumeDb) {
    // Volume gain is applied natively inside AirPlayPipeline.
  }

  @Override
  public void onError(int errorCode, @NonNull String detail) {
    synchronized (stateLock) {
      lastErrorDetail = detail;
    }
    mainHandler.post(
        () -> {
          for (Listener listener : listeners) {
            listener.onError(errorCode, detail);
          }
        });
  }
}
