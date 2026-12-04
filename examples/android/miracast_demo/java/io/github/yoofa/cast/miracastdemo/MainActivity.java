package io.github.yoofa.cast.miracastdemo;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.ListView;
import android.widget.TextView;
import androidx.annotation.NonNull;
import io.github.yoofa.ContextUtils;
import io.github.yoofa.cast.miracast.MiracastPeer;
import io.github.yoofa.cast.miracast.MiracastSink;
import java.util.ArrayList;
import java.util.List;

/** Minimal Android Miracast Sink demo driven by C++ MiracastSink via JNI. */
public class MainActivity extends Activity implements MiracastSink.Listener {
  private static final int PERMISSION_REQUEST_CODE = 2001;

  static {
    System.loadLibrary("miracast_sink_demo_android");
  }

  private MiracastSink sink;
  private TextView stateView;
  private TextView paramsView;
  private TextView logView;
  private EditText directInput;
  private ArrayAdapter<String> peerAdapter;
  private final List<MiracastPeer> peers = new ArrayList<>();
  private final StringBuilder logs = new StringBuilder();

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    ContextUtils.initialize(getApplicationContext());
    setContentView(R.layout.activity_main);

    stateView = findViewById(R.id.tv_state);
    paramsView = findViewById(R.id.tv_params);
    logView = findViewById(R.id.tv_logs);
    directInput = findViewById(R.id.et_direct);

    ListView peerListView = findViewById(R.id.lv_peers);
    peerAdapter = new ArrayAdapter<>(this, android.R.layout.simple_list_item_1, new ArrayList<>());
    peerListView.setAdapter(peerAdapter);
    peerListView.setOnItemClickListener(
        (parent, view, position, id) -> {
          if (position >= 0 && position < peers.size()) {
            MiracastPeer peer = peers.get(position);
            int res = sink.connect(peer.deviceAddress);
            appendLog("connect(" + peer.deviceAddress + ") -> " + res);
          }
        });

    Button btnStart = findViewById(R.id.btn_start);
    Button btnStop = findViewById(R.id.btn_stop);
    Button btnIdr = findViewById(R.id.btn_idr);
    Button btnStats = findViewById(R.id.btn_stats);
    Button btnDirect = findViewById(R.id.btn_direct);

    sink = new MiracastSink(this);

    SurfaceView videoSurfaceView = findViewById(R.id.sv_video);
    videoSurfaceView
        .getHolder()
        .addCallback(
            new SurfaceHolder.Callback() {
              @Override
              public void surfaceCreated(@NonNull SurfaceHolder holder) {
                if (sink != null) {
                  sink.setSurface(holder.getSurface());
                  appendLog("surfaceCreated -> bound");
                }
              }

              @Override
              public void surfaceChanged(
                  @NonNull SurfaceHolder holder, int format, int width, int height) {
                if (sink != null) {
                  sink.setSurface(holder.getSurface());
                }
              }

              @Override
              public void surfaceDestroyed(@NonNull SurfaceHolder holder) {
                if (sink != null) {
                  sink.setSurface(null);
                  appendLog("surfaceDestroyed -> unbound");
                }
              }
            });

    btnStart.setOnClickListener(v -> appendLog("start() -> " + sink.start()));
    btnStop.setOnClickListener(v -> appendLog("stop() -> " + sink.stop()));
    btnIdr.setOnClickListener(v -> appendLog("requestIdr() -> " + sink.requestIdr()));
    btnStats.setOnClickListener(v -> appendLog("stats: " + sink.getStatsSummary()));
    btnDirect.setOnClickListener(
        v -> {
          String target = directInput.getText().toString().trim();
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
          appendLog(
              "startSessionDirect(" + ip + ":" + port + ") -> "
                  + sink.startSessionDirect(ip, port));
        });

    requestNeededPermissions();
    int initRes = sink.initialize("AVE Android Miracast Sink", 19000);
    appendLog("initialize() -> " + initRes);
  }

  @Override
  protected void onDestroy() {
    if (sink != null) {
      sink.shutdown();
      sink = null;
    }
    super.onDestroy();
  }

  private void requestNeededPermissions() {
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

  @Override
  public void onStateChanged(@NonNull String state) {
    runOnUiThread(
        () -> {
          stateView.setText("State: " + state);
          appendLog("State -> " + state);
        });
  }

  @Override
  public void onPeersChanged(@NonNull List<MiracastPeer> newPeers) {
    runOnUiThread(
        () -> {
          peers.clear();
          peers.addAll(newPeers);
          peerAdapter.clear();
          for (MiracastPeer p : peers) {
            peerAdapter.add(p.toString());
          }
          peerAdapter.notifyDataSetChanged();
        });
  }

  @Override
  public void onParametersNegotiated(@NonNull String summary) {
    runOnUiThread(
        () -> {
          paramsView.setText("Params: " + summary);
          appendLog("Params: " + summary);
        });
  }

  @Override
  public void onError(int errorCode, @NonNull String detail) {
    runOnUiThread(() -> appendLog("ERROR(" + errorCode + "): " + detail));
  }

  private void appendLog(String line) {
    logs.append(line).append('\n');
    if (logs.length() > 4000) {
      logs.delete(0, logs.length() - 3000);
    }
    logView.setText(logs.toString());
  }
}
