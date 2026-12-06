package io.github.yoofa.cast.avecast;

import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;
import androidx.activity.OnBackPressedCallback;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Full-screen immersive playback Activity shared by Miracast and AirPlay Screen Mirroring.
 *
 * <p>Attaches its {@link SurfaceView} (or GPU {@link SurfaceTextureGlRenderer}) to the active
 * protocol manager for hardware decoding via AndroidNdkMediaCodec, and exits automatically back to
 * {@link MainActivity} when the source disconnects or an error occurs.
 */
public class CastActivity extends AppCompatActivity implements SurfaceHolder.Callback {
  public static final String EXTRA_MODE = "cast_mode";
  public static final int MODE_MIRACAST = 0;
  public static final int MODE_AIRPLAY = 1;

  private static final String TAG = "CastActivity";
  private static final long OVERLAY_AUTO_HIDE_MS = 4000L;
  private static final long STATS_POLL_INTERVAL_MS = 1000L;
  private static final Pattern RESOLUTION_PATTERN = Pattern.compile("(\\d+)x(\\d+)");

  private final Handler mainHandler = new Handler(Looper.getMainLooper());

  private FrameLayout castRoot;
  private SurfaceView surfaceView;
  private TextView castStatusPill;
  private View topBar;
  private View bottomBar;
  private TextView tvCastTitle;
  private TextView tvCastParams;
  private TextView tvCastStats;
  private View btnCastIdr;

  private int mode = MODE_MIRACAST;
  private boolean overlayVisible = true;
  private boolean closing;
  private boolean useTextureRender;
  private int videoWidth;
  private int videoHeight;
  @Nullable private Surface attachedOutputSurface;
  @Nullable private SurfaceTextureGlRenderer glRenderer;

  private final MiracastSinkManager.Listener miracastListener =
      new MiracastSinkManager.Listener() {
        @Override
        public void onStateChanged(@NonNull String state) {
          if (closing || mode != MODE_MIRACAST) {
            return;
          }
          if ("DISCOVERING".equals(state)
              || "IDLE".equals(state)
              || "ERROR".equals(state)
              || "UNINITIALIZED".equals(state)) {
            exitToWaitingScreen(true);
          }
        }

        @Override
        public void onParametersNegotiated(@NonNull String summary) {
          if (mode == MODE_MIRACAST) {
            applyNegotiatedParams(summary);
          }
        }

        @Override
        public void onError(int errorCode, @NonNull String detail) {
          if (!closing && mode == MODE_MIRACAST) {
            exitToWaitingScreen(true);
          }
        }
      };

  private final AirPlaySinkManager.Listener airplayListener =
      new AirPlaySinkManager.Listener() {
        @Override
        public void onStateChanged(@NonNull String state) {
          if (closing || mode != MODE_AIRPLAY) {
            return;
          }
          if ("ADVERTISING".equals(state)
              || "IDLE".equals(state)
              || "ERROR".equals(state)
              || "UNINITIALIZED".equals(state)) {
            exitToWaitingScreen(true);
          }
        }

        @Override
        public void onClientChanged(@NonNull String clientSummary) {
          if (mode == MODE_AIRPLAY) {
            applyNegotiatedParams(AirPlaySinkManager.getInstance().getParametersSummary());
          }
        }

        @Override
        public void onVideoFormatChanged(int width, int height, @NonNull String mime) {
          if (mode != MODE_AIRPLAY) {
            return;
          }
          if (width > 0 && height > 0) {
            videoWidth = width;
            videoHeight = height;
            updateSurfaceAspectRatio();
          }
          applyNegotiatedParams(AirPlaySinkManager.getInstance().getParametersSummary());
        }

        @Override
        public void onError(int errorCode, @NonNull String detail) {
          if (!closing && mode == MODE_AIRPLAY) {
            exitToWaitingScreen(true);
          }
        }
      };

  private final Runnable hideOverlayRunnable = () -> setOverlayVisible(false);
  private final Runnable statsPollRunnable =
      new Runnable() {
        @Override
        public void run() {
          if (closing) {
            return;
          }
          String stats = getActiveStatsSummary();
          tvCastStats.setText(stats);
          if (stats.contains("v=0/")) {
            castStatusPill.setVisibility(View.VISIBLE);
          } else {
            castStatusPill.setVisibility(View.GONE);
          }
          mainHandler.postDelayed(this, STATS_POLL_INTERVAL_MS);
        }
      };

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    setContentView(R.layout.activity_cast);
    useTextureRender = new CastSettings(this).isTextureRender();
    mode = getIntent().getIntExtra(EXTRA_MODE, MODE_MIRACAST);

    castRoot = findViewById(R.id.castRoot);
    surfaceView = findViewById(R.id.castSurfaceView);
    castStatusPill = findViewById(R.id.castStatusPill);
    topBar = findViewById(R.id.castTopBar);
    bottomBar = findViewById(R.id.castBottomBar);
    tvCastTitle = findViewById(R.id.tvCastTitle);
    tvCastParams = findViewById(R.id.tvCastParams);
    tvCastStats = findViewById(R.id.tvCastStats);
    btnCastIdr = findViewById(R.id.btnCastIdr);

    tvCastTitle.setText(
        mode == MODE_AIRPLAY ? R.string.cast_title_airplay : R.string.cast_title);
    btnCastIdr.setVisibility(mode == MODE_MIRACAST ? View.VISIBLE : View.GONE);

    surfaceView.getHolder().addCallback(this);
    castRoot.setOnClickListener(v -> toggleOverlay());
    castRoot.addOnLayoutChangeListener(
        (v, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom) ->
            updateSurfaceAspectRatio());

    findViewById(R.id.btnCastBack).setOnClickListener(v -> disconnectAndExit());
    findViewById(R.id.btnCastDisconnect).setOnClickListener(v -> disconnectAndExit());
    btnCastIdr.setOnClickListener(
        v -> {
          if (mode == MODE_MIRACAST) {
            MiracastSinkManager.getInstance().requestIdr();
          }
          scheduleOverlayAutoHide();
        });
    findViewById(R.id.btnCastInfo).setOnClickListener(v -> showStreamInfoDialog());

    getOnBackPressedDispatcher()
        .addCallback(
            this,
            new OnBackPressedCallback(true) {
              @Override
              public void handleOnBackPressed() {
                disconnectAndExit();
              }
            });

    enterImmersiveMode();
    applyNegotiatedParams(getActiveParametersSummary());
    scheduleOverlayAutoHide();
  }

  @Override
  protected void onStart() {
    super.onStart();
    if (mode == MODE_AIRPLAY) {
      AirPlaySinkManager.getInstance().addListener(airplayListener);
    } else {
      MiracastSinkManager.getInstance().addListener(miracastListener);
    }
    mainHandler.post(statsPollRunnable);
  }

  @Override
  protected void onResume() {
    super.onResume();
    enterImmersiveMode();
  }

  @Override
  protected void onStop() {
    mainHandler.removeCallbacks(statsPollRunnable);
    mainHandler.removeCallbacks(hideOverlayRunnable);
    if (mode == MODE_AIRPLAY) {
      AirPlaySinkManager.getInstance().removeListener(airplayListener);
    } else {
      MiracastSinkManager.getInstance().removeListener(miracastListener);
    }
    // If the user leaves CastActivity to Home/desktop (not finishing back to
    // MainActivity and not rotating), tear down playback and stop listeners so
    // Wi-Fi P2P / mDNS do not remain active in the background.
    if (!closing && !isFinishing() && !isChangingConfigurations()) {
      closing = true;
      detachSurface();
      MiracastSinkManager.getInstance().stopListening();
      AirPlaySinkManager.getInstance().stopListening();
      finish();
    }
    super.onStop();
  }

  @Override
  protected void onDestroy() {
    detachSurface();
    super.onDestroy();
  }

  @Override
  public void onWindowFocusChanged(boolean hasFocus) {
    super.onWindowFocusChanged(hasFocus);
    if (hasFocus) {
      enterImmersiveMode();
    }
  }

  @Override
  public boolean dispatchKeyEvent(KeyEvent event) {
    if (event.getAction() == KeyEvent.ACTION_DOWN) {
      int code = event.getKeyCode();
      if (code == KeyEvent.KEYCODE_DPAD_CENTER
          || code == KeyEvent.KEYCODE_ENTER
          || code == KeyEvent.KEYCODE_MENU) {
        if (!overlayVisible) {
          setOverlayVisible(true);
          findViewById(R.id.btnCastDisconnect).requestFocus();
          return true;
        }
        scheduleOverlayAutoHide();
      } else if (overlayVisible) {
        scheduleOverlayAutoHide();
      }
    }
    return super.dispatchKeyEvent(event);
  }

  @Override
  public void surfaceCreated(@NonNull SurfaceHolder holder) {
    Rect frame = holder.getSurfaceFrame();
    attachSurface(holder.getSurface(), frame.width(), frame.height());
  }

  @Override
  public void surfaceChanged(@NonNull SurfaceHolder holder, int format, int width, int height) {
    attachSurface(holder.getSurface(), width, height);
  }

  @Override
  public void surfaceDestroyed(@NonNull SurfaceHolder holder) {
    detachSurface();
  }

  private void setActiveSurface(@Nullable Surface surface) {
    if (mode == MODE_AIRPLAY) {
      AirPlaySinkManager.getInstance().setSurface(surface);
    } else {
      MiracastSinkManager.getInstance().setSurface(surface);
    }
  }

  @NonNull
  private String getActiveParametersSummary() {
    return mode == MODE_AIRPLAY
        ? AirPlaySinkManager.getInstance().getParametersSummary()
        : MiracastSinkManager.getInstance().getParametersSummary();
  }

  @NonNull
  private String getActiveStatsSummary() {
    return mode == MODE_AIRPLAY
        ? AirPlaySinkManager.getInstance().getStatsSummary()
        : MiracastSinkManager.getInstance().getStatsSummary();
  }

  private void disconnectActive() {
    if (mode == MODE_AIRPLAY) {
      AirPlaySinkManager.getInstance().disconnect();
    } else {
      MiracastSinkManager.getInstance().disconnect();
    }
  }

  private void attachSurface(@Nullable Surface outputSurface, int width, int height) {
    if (closing || outputSurface == null) {
      return;
    }
    if (outputSurface == attachedOutputSurface) {
      if (glRenderer != null && width > 0 && height > 0) {
        glRenderer.resize(width, height);
      }
      return;
    }

    detachSurface();
    attachedOutputSurface = outputSurface;

    if (useTextureRender) {
      SurfaceTextureGlRenderer renderer = new SurfaceTextureGlRenderer();
      Surface producerSurface = renderer.start(outputSurface, width, height);
      if (producerSurface != null) {
        glRenderer = renderer;
        setActiveSurface(producerSurface);
        return;
      }
      Log.w(TAG, "TextureRender initialization failed; falling back to direct SurfaceView");
    }

    setActiveSurface(outputSurface);
  }

  private void detachSurface() {
    if (attachedOutputSurface == null && glRenderer == null) {
      return;
    }
    attachedOutputSurface = null;
    // Detach producer surface from native MediaCodec before releasing EGL/SurfaceTexture.
    setActiveSurface(null);
    if (glRenderer != null) {
      glRenderer.release();
      glRenderer = null;
    }
  }

  private void applyNegotiatedParams(@NonNull String summary) {
    tvCastParams.setText(summary);
    Matcher matcher = RESOLUTION_PATTERN.matcher(summary);
    if (matcher.find()) {
      try {
        int w = Integer.parseInt(matcher.group(1));
        int h = Integer.parseInt(matcher.group(2));
        if (w > 0 && h > 0) {
          videoWidth = w;
          videoHeight = h;
          updateSurfaceAspectRatio();
        }
      } catch (NumberFormatException ignored) {
        // Ignore malformed dimension text.
      }
    }
  }

  private void updateSurfaceAspectRatio() {
    int rootW = castRoot.getWidth();
    int rootH = castRoot.getHeight();
    if (rootW <= 0 || rootH <= 0 || videoWidth <= 0 || videoHeight <= 0) {
      return;
    }
    double videoAspect = (double) videoWidth / (double) videoHeight;
    double viewAspect = (double) rootW / (double) rootH;
    int targetW = rootW;
    int targetH = rootH;
    if (videoAspect > viewAspect) {
      targetH = Math.max(1, (int) Math.round(rootW / videoAspect));
    } else {
      targetW = Math.max(1, (int) Math.round(rootH * videoAspect));
    }

    FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) surfaceView.getLayoutParams();
    if (lp.width != targetW || lp.height != targetH) {
      lp.width = targetW;
      lp.height = targetH;
      lp.gravity = Gravity.CENTER;
      surfaceView.setLayoutParams(lp);
    }
  }

  private void toggleOverlay() {
    setOverlayVisible(!overlayVisible);
  }

  private void setOverlayVisible(boolean visible) {
    overlayVisible = visible;
    int vis = visible ? View.VISIBLE : View.GONE;
    topBar.setVisibility(vis);
    bottomBar.setVisibility(vis);
    if (visible) {
      scheduleOverlayAutoHide();
    } else {
      mainHandler.removeCallbacks(hideOverlayRunnable);
      enterImmersiveMode();
    }
  }

  private void scheduleOverlayAutoHide() {
    mainHandler.removeCallbacks(hideOverlayRunnable);
    mainHandler.postDelayed(hideOverlayRunnable, OVERLAY_AUTO_HIDE_MS);
  }

  private void showStreamInfoDialog() {
    mainHandler.removeCallbacks(hideOverlayRunnable);
    String params = getActiveParametersSummary();
    String stats = getActiveStatsSummary();
    String renderMode =
        glRenderer != null ? "Render: TextureRender (GPU)" : "Render: SurfaceView (HW Direct)";
    String message =
        (params.isEmpty() ? "" : params + "\n") + renderMode + "\n\n" + stats;
    new MaterialAlertDialogBuilder(this)
        .setTitle(R.string.cast_info)
        .setMessage(message)
        .setPositiveButton(android.R.string.ok, (d, w) -> scheduleOverlayAutoHide())
        .setOnDismissListener(d -> scheduleOverlayAutoHide())
        .show();
  }

  private void disconnectAndExit() {
    if (closing) {
      return;
    }
    closing = true;
    detachSurface();
    disconnectActive();
    finish();
  }

  private void exitToWaitingScreen(boolean showToast) {
    if (closing) {
      return;
    }
    closing = true;
    detachSurface();
    if (showToast) {
      Toast.makeText(
              this,
              mode == MODE_AIRPLAY
                  ? R.string.cast_disconnected_toast_airplay
                  : R.string.cast_disconnected_toast,
              Toast.LENGTH_SHORT)
          .show();
    }
    finish();
  }

  @SuppressWarnings("deprecation")
  private void enterImmersiveMode() {
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
      WindowInsetsController controller = getWindow().getInsetsController();
      if (controller != null) {
        controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
        controller.setSystemBarsBehavior(
            WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
      }
    } else {
      getWindow()
          .getDecorView()
          .setSystemUiVisibility(
              View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                  | View.SYSTEM_UI_FLAG_FULLSCREEN
                  | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                  | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                  | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                  | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }
  }
}
