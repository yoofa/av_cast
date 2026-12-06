package io.github.yoofa.cast.airplay;

import android.view.Surface;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import org.jni_zero.CalledByNative;
import org.jni_zero.JNINamespace;
import org.jni_zero.JniType;
import org.jni_zero.NativeMethods;

/**
 * Android Java facade over native C++ {@code ave::cast::airplay::AirPlaySink}.
 *
 * <p>Uses jni_zero {@code @JniType} annotations for zero-boilerplate string conversions.
 */
@JNINamespace("ave::jni")
public class AirPlaySink {
  public interface Listener {
    void onStateChanged(@NonNull String state);

    void onClientConnected(@NonNull String name, @NonNull String model, @NonNull String ip);

    void onClientDisconnected(@NonNull String name, @NonNull String ip);

    void onVideoFormatChanged(int width, int height, @NonNull String mime);

    void onAudioVolumeChanged(float volumeDb);

    void onError(int errorCode, @NonNull String detail);
  }

  private final Listener listener;
  private long nativeHandle;
  @Nullable private Surface pendingSurface;
  private boolean pendingFreerun = true;

  public AirPlaySink(@NonNull Listener listener) {
    this.listener = listener;
  }

  public int initialize(@NonNull String deviceName, int serverPort, boolean supportHevc) {
    if (nativeHandle != 0) {
      return 0;
    }
    nativeHandle = AirPlaySinkJni.get().create(this, deviceName, serverPort, supportHevc);
    if (nativeHandle == 0) {
      return -1;
    }
    AirPlaySinkJni.get().setFreerun(nativeHandle, pendingFreerun);
    if (pendingSurface != null) {
      AirPlaySinkJni.get().setSurface(nativeHandle, pendingSurface);
    }
    return AirPlaySinkJni.get().initialize(nativeHandle);
  }

  public void setSurface(@Nullable Surface surface) {
    pendingSurface = surface;
    if (nativeHandle != 0) {
      AirPlaySinkJni.get().setSurface(nativeHandle, surface);
    }
  }

  public void setFreerun(boolean freerun) {
    pendingFreerun = freerun;
    if (nativeHandle != 0) {
      AirPlaySinkJni.get().setFreerun(nativeHandle, freerun);
    }
  }

  public int start() {
    return nativeHandle != 0 ? AirPlaySinkJni.get().start(nativeHandle) : -1;
  }

  public int stop() {
    return nativeHandle != 0 ? AirPlaySinkJni.get().stop(nativeHandle) : -1;
  }

  public int disconnect() {
    return nativeHandle != 0 ? AirPlaySinkJni.get().disconnect(nativeHandle) : -1;
  }

  public int getServerPort() {
    return nativeHandle != 0 ? AirPlaySinkJni.get().getServerPort(nativeHandle) : 0;
  }

  @NonNull
  public String getStatsSummary() {
    return nativeHandle != 0 ? AirPlaySinkJni.get().getStatsSummary(nativeHandle) : "uninitialized";
  }

  public void shutdown() {
    if (nativeHandle != 0) {
      long handle = nativeHandle;
      nativeHandle = 0;
      AirPlaySinkJni.get().destroy(handle);
    }
  }

  @CalledByNative
  private void onNativeStateChanged(@JniType("std::string") String state) {
    listener.onStateChanged(state);
  }

  @CalledByNative
  private void onNativeClientConnected(
      @JniType("std::string") String name,
      @JniType("std::string") String model,
      @JniType("std::string") String ip) {
    listener.onClientConnected(name, model, ip);
  }

  @CalledByNative
  private void onNativeClientDisconnected(
      @JniType("std::string") String name, @JniType("std::string") String ip) {
    listener.onClientDisconnected(name, ip);
  }

  @CalledByNative
  private void onNativeVideoFormatChanged(
      int width, int height, @JniType("std::string") String mime) {
    listener.onVideoFormatChanged(width, height, mime);
  }

  @CalledByNative
  private void onNativeAudioVolumeChanged(float volumeDb) {
    listener.onAudioVolumeChanged(volumeDb);
  }

  @CalledByNative
  private void onNativeError(int errorCode, @JniType("std::string") @Nullable String detail) {
    listener.onError(errorCode, detail != null ? detail : "");
  }

  @NativeMethods
  interface Natives {
    long create(
        AirPlaySink caller,
        @JniType("std::string") String deviceName,
        int serverPort,
        boolean supportHevc);

    int initialize(long handle);

    int start(long handle);

    int stop(long handle);

    int disconnect(long handle);

    int getServerPort(long handle);

    void setSurface(long handle, @Nullable Surface surface);

    void setFreerun(long handle, boolean freerun);

    @JniType("std::string")
    String getStatsSummary(long handle);

    void destroy(long handle);
  }
}
