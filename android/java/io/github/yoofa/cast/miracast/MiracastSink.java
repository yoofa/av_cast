package io.github.yoofa.cast.miracast;

import android.view.Surface;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import java.util.ArrayList;
import java.util.List;
import org.jni_zero.CalledByNative;
import org.jni_zero.JNINamespace;
import org.jni_zero.JniType;
import org.jni_zero.NativeMethods;

/**
 * Android Java facade over native C++ {@code ave::cast::miracast::MiracastSink}.
 *
 * <p>Uses jni_zero {@code @JniType} annotations for zero-boilerplate string and array conversions.
 */
@JNINamespace("ave::jni")
public class MiracastSink {
  public interface Listener {
    void onStateChanged(@NonNull String state);

    void onPeersChanged(@NonNull List<MiracastPeer> peers);

    void onParametersNegotiated(@NonNull String summary);

    void onError(int errorCode, @NonNull String detail);
  }

  private final Listener listener;
  private long nativeHandle;
  @Nullable private Surface pendingSurface;
  private boolean pendingFreerun = true;

  public MiracastSink(@NonNull Listener listener) {
    this.listener = listener;
  }

  public int initialize(@NonNull String deviceName, int rtpPort) {
    if (nativeHandle != 0) {
      return 0;
    }
    nativeHandle = MiracastSinkJni.get().create(this, deviceName, rtpPort);
    if (nativeHandle == 0) {
      return -1;
    }
    MiracastSinkJni.get().setFreerun(nativeHandle, pendingFreerun);
    if (pendingSurface != null) {
      MiracastSinkJni.get().setSurface(nativeHandle, pendingSurface);
    }
    return MiracastSinkJni.get().initialize(nativeHandle);
  }

  public void setSurface(@Nullable Surface surface) {
    pendingSurface = surface;
    if (nativeHandle != 0) {
      MiracastSinkJni.get().setSurface(nativeHandle, surface);
    }
  }

  public void setFreerun(boolean freerun) {
    pendingFreerun = freerun;
    if (nativeHandle != 0) {
      MiracastSinkJni.get().setFreerun(nativeHandle, freerun);
    }
  }

  public int start() {
    return nativeHandle != 0 ? MiracastSinkJni.get().start(nativeHandle) : -1;
  }

  public int stop() {
    return nativeHandle != 0 ? MiracastSinkJni.get().stop(nativeHandle) : -1;
  }

  public int connect(@NonNull String peerAddress) {
    return nativeHandle != 0 ? MiracastSinkJni.get().connect(nativeHandle, peerAddress) : -1;
  }

  public int startSessionDirect(@NonNull String peerIp, int rtspPort) {
    return nativeHandle != 0
        ? MiracastSinkJni.get().startSessionDirect(nativeHandle, peerIp, rtspPort)
        : -1;
  }

  public int requestIdr() {
    return nativeHandle != 0 ? MiracastSinkJni.get().requestIdr(nativeHandle) : -1;
  }

  public int disconnect() {
    return nativeHandle != 0 ? MiracastSinkJni.get().disconnect(nativeHandle) : -1;
  }

  @NonNull
  public String getStatsSummary() {
    return nativeHandle != 0 ? MiracastSinkJni.get().getStatsSummary(nativeHandle) : "uninitialized";
  }

  public void shutdown() {
    if (nativeHandle != 0) {
      long handle = nativeHandle;
      nativeHandle = 0;
      MiracastSinkJni.get().destroy(handle);
    }
  }

  @CalledByNative
  private void onNativeStateChanged(@JniType("std::string") String state) {
    listener.onStateChanged(state);
  }

  @CalledByNative
  private void onNativePeersChanged(
      @JniType("std::vector<std::string>") String[] addresses,
      @JniType("std::vector<std::string>") String[] names,
      @JniType("std::vector<bool>") boolean[] hasWfd,
      @JniType("std::vector<bool>") boolean[] isWfdSource,
      @JniType("std::vector<int32_t>") int[] rtspPorts) {
    List<MiracastPeer> list = new ArrayList<>();
    int count = addresses != null ? addresses.length : 0;
    for (int i = 0; i < count; i++) {
      String addr = addresses[i] != null ? addresses[i] : "";
      String name = (names != null && i < names.length && names[i] != null) ? names[i] : "";
      boolean wfd = hasWfd != null && i < hasWfd.length && hasWfd[i];
      boolean src = isWfdSource != null && i < isWfdSource.length && isWfdSource[i];
      int port = (rtspPorts != null && i < rtspPorts.length) ? rtspPorts[i] : 7236;
      list.add(new MiracastPeer(addr, name, wfd, src, port));
    }
    listener.onPeersChanged(list);
  }

  @CalledByNative
  private void onNativeParametersNegotiated(@JniType("std::string") String summary) {
    listener.onParametersNegotiated(summary);
  }

  @CalledByNative
  private void onNativeError(int errorCode, @JniType("std::string") @Nullable String detail) {
    listener.onError(errorCode, detail != null ? detail : "");
  }

  @NativeMethods
  interface Natives {
    long create(MiracastSink caller, @JniType("std::string") String deviceName, int rtpPort);

    int initialize(long handle);

    int start(long handle);

    int stop(long handle);

    int connect(long handle, @JniType("std::string") String peerAddress);

    int startSessionDirect(long handle, @JniType("std::string") String peerIp, int rtspPort);

    int requestIdr(long handle);

    int disconnect(long handle);

    void setSurface(long handle, @Nullable Surface surface);

    void setFreerun(long handle, boolean freerun);

    @JniType("std::string")
    String getStatsSummary(long handle);

    void destroy(long handle);
  }
}
