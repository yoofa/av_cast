package io.github.yoofa.cast.miracast;

import androidx.annotation.NonNull;

/** Immutable snapshot of a Wi-Fi Direct / Miracast peer. */
public final class MiracastPeer {
  public final String deviceAddress;
  public final String deviceName;
  public final boolean hasWfd;
  public final boolean isWfdSource;
  public final int rtspPort;

  public MiracastPeer(
      @NonNull String deviceAddress,
      @NonNull String deviceName,
      boolean hasWfd,
      boolean isWfdSource,
      int rtspPort) {
    this.deviceAddress = deviceAddress;
    this.deviceName = deviceName;
    this.hasWfd = hasWfd;
    this.isWfdSource = isWfdSource;
    this.rtspPort = rtspPort;
  }

  @Override
  @NonNull
  public String toString() {
    if (!hasWfd) {
      return deviceName + " (" + deviceAddress + ")";
    }
    return deviceName
        + " ("
        + deviceAddress
        + ", "
        + (isWfdSource ? "WFD Source" : "WFD")
        + " :"
        + rtspPort
        + ")";
  }
}
