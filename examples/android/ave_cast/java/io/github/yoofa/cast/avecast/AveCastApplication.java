package io.github.yoofa.cast.avecast;

import android.app.Application;
import io.github.yoofa.ContextUtils;

/** Application entry point initializing native JNI context and the singleton MiracastSink. */
public class AveCastApplication extends Application {
  static {
    System.loadLibrary("ave_cast_android");
  }

  @Override
  public void onCreate() {
    super.onCreate();
    ContextUtils.initialize(getApplicationContext());
    MiracastSinkManager.getInstance().init(this);
    AirPlaySinkManager.getInstance().init(this);
  }
}
