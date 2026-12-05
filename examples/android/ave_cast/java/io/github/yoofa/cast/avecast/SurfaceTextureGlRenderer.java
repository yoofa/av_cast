package io.github.yoofa.cast.avecast;

import android.graphics.SurfaceTexture;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.opengl.Matrix;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.util.Log;
import android.view.Surface;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.Objects;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Renders hardware-decoded frames from a {@link SurfaceTexture} onto a {@link SurfaceView}'s {@link
 * Surface} via OpenGL ES 2.0 ({@code GL_TEXTURE_EXTERNAL_OES}).
 *
 * <p>This forces video output through the GPU RGBA graphics plane instead of SurfaceFlinger's
 * direct YUV hardware video overlay, bypassing high-latency TV PQ/VPP overlay paths on platforms
 * where hardware overlay adds noticeable display delay.
 */
final class SurfaceTextureGlRenderer {
  private static final String TAG = "SurfaceTextureGlRenderer";

  private static final String VERTEX_SHADER =
      "attribute vec4 aPosition;\n"
          + "attribute vec4 aTexCoord;\n"
          + "uniform mat4 uTexMatrix;\n"
          + "varying vec2 vTexCoord;\n"
          + "void main() {\n"
          + "  gl_Position = aPosition;\n"
          + "  vTexCoord = (uTexMatrix * aTexCoord).xy;\n"
          + "}\n";

  private static final String FRAGMENT_SHADER =
      "#extension GL_OES_EGL_image_external : require\n"
          + "precision mediump float;\n"
          + "varying vec2 vTexCoord;\n"
          + "uniform samplerExternalOES sTexture;\n"
          + "void main() {\n"
          + "  gl_FragColor = texture2D(sTexture, vTexCoord);\n"
          + "}\n";

  // Full-screen quad (GL_TRIANGLE_STRIP): (x, y) position and (u, v) texture coordinates.
  private static final float[] QUAD_POSITIONS = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
  };

  private static final float[] QUAD_TEX_COORDS = {
    0.0f, 0.0f,
    1.0f, 0.0f,
    0.0f, 1.0f,
    1.0f, 1.0f,
  };

  private final FloatBuffer positionBuffer;
  private final FloatBuffer texCoordBuffer;
  private final float[] texMatrix = new float[16];

  @Nullable private HandlerThread glThread;
  @Nullable private Handler glHandler;

  private EGLDisplay eglDisplay = EGL14.EGL_NO_DISPLAY;
  private EGLContext eglContext = EGL14.EGL_NO_CONTEXT;
  private EGLSurface eglSurface = EGL14.EGL_NO_SURFACE;
  private int programId;
  private int positionHandle;
  private int texCoordHandle;
  private int texMatrixHandle;
  private int textureUniformHandle;
  private int oesTextureId;

  @Nullable private SurfaceTexture surfaceTexture;
  @Nullable private Surface inputSurface;

  private int viewportWidth = 1;
  private int viewportHeight = 1;
  private boolean hasRenderedFrame;
  private volatile boolean released;

  SurfaceTextureGlRenderer() {
    positionBuffer = createFloatBuffer(QUAD_POSITIONS);
    texCoordBuffer = createFloatBuffer(QUAD_TEX_COORDS);
    Matrix.setIdentityM(texMatrix, 0);
  }

  /**
   * Initializes EGL/GL on a dedicated render thread targeting {@code outputSurface} and returns the
   * producer {@link Surface} backed by a {@link SurfaceTexture} for MediaCodec decoding.
   *
   * @return The producer {@link Surface}, or {@code null} if EGL/GL initialization failed.
   */
  @Nullable
  Surface start(@NonNull Surface outputSurface, int width, int height) {
    if (released) {
      return null;
    }
    HandlerThread thread = new HandlerThread("ave-gl-render", Process.THREAD_PRIORITY_DISPLAY);
    thread.start();
    Handler handler = new Handler(thread.getLooper());
    glThread = thread;
    glHandler = handler;

    final CountDownLatch latch = new CountDownLatch(1);
    final AtomicReference<Surface> createdSurface = new AtomicReference<>();
    handler.post(
        () -> {
          try {
            viewportWidth = Math.max(1, width);
            viewportHeight = Math.max(1, height);
            if (initGlOnThread(outputSurface)) {
              createdSurface.set(inputSurface);
            } else {
              releaseGlOnThread();
            }
          } finally {
            latch.countDown();
          }
        });

    try {
      latch.await();
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      release();
      return null;
    }

    Surface producer = createdSurface.get();
    if (producer == null) {
      release();
    }
    return producer;
  }

  void resize(int width, int height) {
    Handler handler = glHandler;
    if (released || handler == null || width <= 0 || height <= 0) {
      return;
    }
    handler.post(
        () -> {
          if (released || Objects.equals(eglSurface, EGL14.EGL_NO_SURFACE)) {
            return;
          }
          viewportWidth = width;
          viewportHeight = height;
          if (hasRenderedFrame) {
            drawCurrentTextureOnThread();
          }
        });
  }

  void release() {
    if (released) {
      return;
    }
    released = true;

    Handler handler = glHandler;
    HandlerThread thread = glThread;
    glHandler = null;
    glThread = null;

    if (handler != null) {
      final CountDownLatch latch = new CountDownLatch(1);
      boolean posted =
          handler.post(
              () -> {
                try {
                  releaseGlOnThread();
                } finally {
                  latch.countDown();
                }
              });
      if (posted) {
        try {
          latch.await();
        } catch (InterruptedException e) {
          Thread.currentThread().interrupt();
        }
      }
    }
    if (thread != null) {
      thread.quitSafely();
    }
  }

  private boolean initGlOnThread(@NonNull Surface outputSurface) {
    eglDisplay = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
    if (Objects.equals(eglDisplay, EGL14.EGL_NO_DISPLAY)) {
      Log.e(TAG, "eglGetDisplay failed");
      return false;
    }
    int[] version = new int[2];
    if (!EGL14.eglInitialize(eglDisplay, version, 0, version, 1)) {
      Log.e(TAG, "eglInitialize failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
      eglDisplay = EGL14.EGL_NO_DISPLAY;
      return false;
    }

    int[] configAttribs = {
      EGL14.EGL_RED_SIZE, 8,
      EGL14.EGL_GREEN_SIZE, 8,
      EGL14.EGL_BLUE_SIZE, 8,
      EGL14.EGL_ALPHA_SIZE, 8,
      EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
      EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT,
      EGL14.EGL_NONE
    };
    EGLConfig[] configs = new EGLConfig[1];
    int[] numConfigs = new int[1];
    if (!EGL14.eglChooseConfig(
            eglDisplay, configAttribs, 0, configs, 0, configs.length, numConfigs, 0)
        || numConfigs[0] <= 0) {
      Log.e(TAG, "eglChooseConfig failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
      return false;
    }

    int[] contextAttribs = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE};
    eglContext =
        EGL14.eglCreateContext(
            eglDisplay, configs[0], EGL14.EGL_NO_CONTEXT, contextAttribs, 0);
    if (Objects.equals(eglContext, EGL14.EGL_NO_CONTEXT)) {
      Log.e(TAG, "eglCreateContext failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
      return false;
    }

    int[] surfaceAttribs = {EGL14.EGL_NONE};
    eglSurface =
        EGL14.eglCreateWindowSurface(eglDisplay, configs[0], outputSurface, surfaceAttribs, 0);
    if (Objects.equals(eglSurface, EGL14.EGL_NO_SURFACE)) {
      Log.e(TAG, "eglCreateWindowSurface failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
      return false;
    }

    if (!EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext)) {
      Log.e(TAG, "eglMakeCurrent failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
      return false;
    }

    // Avoid blocking the GL thread for an extra vsync period; SurfaceFlinger latches smoothly.
    EGL14.eglSwapInterval(eglDisplay, 0);

    programId = createProgram(VERTEX_SHADER, FRAGMENT_SHADER);
    if (programId == 0) {
      return false;
    }
    positionHandle = GLES20.glGetAttribLocation(programId, "aPosition");
    texCoordHandle = GLES20.glGetAttribLocation(programId, "aTexCoord");
    texMatrixHandle = GLES20.glGetUniformLocation(programId, "uTexMatrix");
    textureUniformHandle = GLES20.glGetUniformLocation(programId, "sTexture");

    int[] textures = new int[1];
    GLES20.glGenTextures(1, textures, 0);
    oesTextureId = textures[0];
    GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTextureId);
    GLES20.glTexParameteri(
        GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
    GLES20.glTexParameteri(
        GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
    GLES20.glTexParameteri(
        GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
    GLES20.glTexParameteri(
        GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
    GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, 0);

    // Clear initial output surface to opaque black.
    GLES20.glViewport(0, 0, viewportWidth, viewportHeight);
    GLES20.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
    EGL14.eglSwapBuffers(eglDisplay, eglSurface);

    surfaceTexture = new SurfaceTexture(oesTextureId);
    surfaceTexture.setOnFrameAvailableListener(this::onFrameAvailableOnThread, glHandler);
    inputSurface = new Surface(surfaceTexture);

    Log.i(TAG, "TextureRender initialized (" + viewportWidth + "x" + viewportHeight + ")");
    return true;
  }

  private void onFrameAvailableOnThread(SurfaceTexture st) {
    if (released || surfaceTexture == null || Objects.equals(eglSurface, EGL14.EGL_NO_SURFACE)) {
      return;
    }
    try {
      st.updateTexImage();
      st.getTransformMatrix(texMatrix);
    } catch (RuntimeException e) {
      Log.w(TAG, "updateTexImage failed: " + e.getMessage());
      return;
    }
    hasRenderedFrame = true;
    drawCurrentTextureOnThread();
  }

  private void drawCurrentTextureOnThread() {
    GLES20.glViewport(0, 0, viewportWidth, viewportHeight);
    GLES20.glUseProgram(programId);

    GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
    GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTextureId);
    GLES20.glUniform1i(textureUniformHandle, 0);
    GLES20.glUniformMatrix4fv(texMatrixHandle, 1, false, texMatrix, 0);

    GLES20.glEnableVertexAttribArray(positionHandle);
    GLES20.glVertexAttribPointer(positionHandle, 2, GLES20.GL_FLOAT, false, 0, positionBuffer);
    GLES20.glEnableVertexAttribArray(texCoordHandle);
    GLES20.glVertexAttribPointer(texCoordHandle, 2, GLES20.GL_FLOAT, false, 0, texCoordBuffer);

    GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);

    GLES20.glDisableVertexAttribArray(positionHandle);
    GLES20.glDisableVertexAttribArray(texCoordHandle);
    GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, 0);
    GLES20.glUseProgram(0);

    if (!EGL14.eglSwapBuffers(eglDisplay, eglSurface)) {
      int err = EGL14.eglGetError();
      Log.w(TAG, "eglSwapBuffers failed: 0x" + Integer.toHexString(err));
    }
  }

  private void releaseGlOnThread() {
    if (surfaceTexture != null) {
      surfaceTexture.setOnFrameAvailableListener(null);
    }
    if (inputSurface != null) {
      inputSurface.release();
      inputSurface = null;
    }
    if (surfaceTexture != null) {
      surfaceTexture.release();
      surfaceTexture = null;
    }
    if (oesTextureId != 0) {
      GLES20.glDeleteTextures(1, new int[] {oesTextureId}, 0);
      oesTextureId = 0;
    }
    if (programId != 0) {
      GLES20.glDeleteProgram(programId);
      programId = 0;
    }
    if (!Objects.equals(eglDisplay, EGL14.EGL_NO_DISPLAY)) {
      EGL14.eglMakeCurrent(
          eglDisplay, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
      if (!Objects.equals(eglSurface, EGL14.EGL_NO_SURFACE)) {
        EGL14.eglDestroySurface(eglDisplay, eglSurface);
        eglSurface = EGL14.EGL_NO_SURFACE;
      }
      if (!Objects.equals(eglContext, EGL14.EGL_NO_CONTEXT)) {
        EGL14.eglDestroyContext(eglDisplay, eglContext);
        eglContext = EGL14.EGL_NO_CONTEXT;
      }
      EGL14.eglTerminate(eglDisplay);
      eglDisplay = EGL14.EGL_NO_DISPLAY;
    }
    hasRenderedFrame = false;
  }

  private static int createProgram(String vertexSource, String fragmentSource) {
    int vertexShader = compileShader(GLES20.GL_VERTEX_SHADER, vertexSource);
    if (vertexShader == 0) {
      return 0;
    }
    int fragmentShader = compileShader(GLES20.GL_FRAGMENT_SHADER, fragmentSource);
    if (fragmentShader == 0) {
      GLES20.glDeleteShader(vertexShader);
      return 0;
    }

    int program = GLES20.glCreateProgram();
    if (program == 0) {
      GLES20.glDeleteShader(vertexShader);
      GLES20.glDeleteShader(fragmentShader);
      return 0;
    }
    GLES20.glAttachShader(program, vertexShader);
    GLES20.glAttachShader(program, fragmentShader);
    GLES20.glLinkProgram(program);

    GLES20.glDeleteShader(vertexShader);
    GLES20.glDeleteShader(fragmentShader);

    int[] linkStatus = new int[1];
    GLES20.glGetProgramiv(program, GLES20.GL_LINK_STATUS, linkStatus, 0);
    if (linkStatus[0] != GLES20.GL_TRUE) {
      Log.e(TAG, "glLinkProgram failed: " + GLES20.glGetProgramInfoLog(program));
      GLES20.glDeleteProgram(program);
      return 0;
    }
    return program;
  }

  private static int compileShader(int type, String source) {
    int shader = GLES20.glCreateShader(type);
    if (shader == 0) {
      return 0;
    }
    GLES20.glShaderSource(shader, source);
    GLES20.glCompileShader(shader);
    int[] compiled = new int[1];
    GLES20.glGetShaderiv(shader, GLES20.GL_COMPILE_STATUS, compiled, 0);
    if (compiled[0] == 0) {
      Log.e(TAG, "glCompileShader(" + type + ") failed: " + GLES20.glGetShaderInfoLog(shader));
      GLES20.glDeleteShader(shader);
      return 0;
    }
    return shader;
  }

  private static FloatBuffer createFloatBuffer(float[] coords) {
    ByteBuffer bb = ByteBuffer.allocateDirect(coords.length * Float.BYTES);
    bb.order(ByteOrder.nativeOrder());
    FloatBuffer fb = bb.asFloatBuffer();
    fb.put(coords);
    fb.position(0);
    return fb;
  }
}
