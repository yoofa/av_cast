package io.github.yoofa.cast.avecast;

import android.content.Context;
import android.content.SharedPreferences;
import androidx.annotation.NonNull;

/** Persistent preferences for AVE Cast. */
public final class CastSettings {
  private static final String PREFS_NAME = "ave_cast_settings";
  private static final String KEY_DEVICE_NAME = "device_name";
  private static final String KEY_RTP_PORT = "rtp_port";
  private static final String KEY_AIRPLAY_PORT = "airplay_port";
  private static final String KEY_FREERUN = "freerun";
  private static final String KEY_AUTO_LISTEN = "auto_listen";
  private static final String KEY_TEXTURE_RENDER = "texture_render";

  public static final String DEFAULT_DEVICE_NAME = "AVE Cast";
  public static final int DEFAULT_RTP_PORT = 19000;
  public static final int DEFAULT_AIRPLAY_PORT = 7000;

  private final SharedPreferences prefs;

  public CastSettings(@NonNull Context context) {
    this.prefs =
        context.getApplicationContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
  }

  @NonNull
  public String getDeviceName() {
    String name = prefs.getString(KEY_DEVICE_NAME, DEFAULT_DEVICE_NAME);
    if (name == null || name.trim().isEmpty()) {
      return DEFAULT_DEVICE_NAME;
    }
    return name.trim();
  }

  public void setDeviceName(@NonNull String deviceName) {
    String trimmed = deviceName.trim();
    if (trimmed.isEmpty()) {
      trimmed = DEFAULT_DEVICE_NAME;
    }
    prefs.edit().putString(KEY_DEVICE_NAME, trimmed).apply();
  }

  public int getRtpPort() {
    int port = prefs.getInt(KEY_RTP_PORT, DEFAULT_RTP_PORT);
    if (port < 0 || port > 65535) {
      return DEFAULT_RTP_PORT;
    }
    return port;
  }

  public void setRtpPort(int rtpPort) {
    int clamped = (rtpPort >= 0 && rtpPort <= 65535) ? rtpPort : DEFAULT_RTP_PORT;
    prefs.edit().putInt(KEY_RTP_PORT, clamped).apply();
  }

  public int getAirPlayPort() {
    int port = prefs.getInt(KEY_AIRPLAY_PORT, DEFAULT_AIRPLAY_PORT);
    if (port < 0 || port > 65535) {
      return DEFAULT_AIRPLAY_PORT;
    }
    return port;
  }

  public void setAirPlayPort(int port) {
    int clamped = (port >= 0 && port <= 65535) ? port : DEFAULT_AIRPLAY_PORT;
    prefs.edit().putInt(KEY_AIRPLAY_PORT, clamped).apply();
  }

  public boolean isFreerun() {
    return prefs.getBoolean(KEY_FREERUN, true);
  }

  public void setFreerun(boolean freerun) {
    prefs.edit().putBoolean(KEY_FREERUN, freerun).apply();
  }

  public boolean isAutoListen() {
    return prefs.getBoolean(KEY_AUTO_LISTEN, false);
  }

  public void setAutoListen(boolean autoListen) {
    prefs.edit().putBoolean(KEY_AUTO_LISTEN, autoListen).apply();
  }

  public boolean isTextureRender() {
    return prefs.getBoolean(KEY_TEXTURE_RENDER, false);
  }

  public void setTextureRender(boolean textureRender) {
    prefs.edit().putBoolean(KEY_TEXTURE_RENDER, textureRender).apply();
  }
}
