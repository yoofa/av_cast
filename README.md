# av_cast — Miracast (Wi-Fi Display) Sink

Cross-platform C++ Miracast (Wi-Fi Display 1.1) Sink built on top of `base/net/wifi_p2p`, `base/net` (`SocketThread`, `AsyncTCPSocket`, `AsyncUDPSocket`), `media/modules/mpeg2ts` (`TSParser`), `media/codec`, `media/video`, and `media/audio`.

## Demo & Latency

### AVE Cast Main UI (Android TV / Material 3)

![AVE Cast Main UI](docs/main_cap.png)

### End-to-End Latency Measurement (~100 ms)

Xiaomi Pad 5 Pro casting to a Xiaomi TV Box running `AveCast.apk` (~100 ms glass-to-glass latency):

![Latency Measurement (~100ms, Xiaomi Pad 5 Pro -> Xiaomi TV Box)](docs/latency_measure.jpg)

## Architecture

```text
MiracastSink  (av_cast/miracast/miracast_sink.{h,cc})
 ├── WfdDeviceInfo       — WFD Device Information Subelement (ID 0 / ID 9) publish & parse
 ├── base::WifiP2pManager — Wi-Fi Direct discovery, listen, connection, IP negotiation
 ├── MiracastSession     — RTSP TCP control plane (WFD M1–M16 state machine)
 │    ├── RtspMessage / RtspMessageFramer
 │    ├── WfdCapabilities (M3 GET_PARAMETER reporting)
 │    ├── WfdSessionParameters (M4/M5/M13 parsing, Transport/Session headers)
 │    └── CSeq transaction tracking, M16 Keep-Alive watchdog, M13 rate-limited IDR, M8 Teardown
 └── MiracastPipeline    — Media data plane (UDP RTP PT=33 -> loss detection -> TSParser)
```

## Directory Layout

- `av_cast/miracast/` — Core C++ Miracast Sink, Session, Pipeline, RTSP framer, and unit tests
- `av_cast/miracast/wfd/` — WFD Device Info IE, Sink Capabilities, and `text/parameters` codecs
- `av_cast/android/` — Android `jni_zero` bindings (`MiracastSink.java`, `miracast_sink_jni.cc`)
- `av_cast/examples/linux/` — Interactive Linux CLI (`miracast_sink_cli`) with GTK3 display window, PulseAudio/ALSA playback, `--dump-ts`, `--replay-ts`, and `--direct`
- `av_cast/examples/android/ave_cast/` — Material 3 Android / Android TV app (`AveCast.apk`) supporting direct `SurfaceView` HW rendering and EGL `TextureRender` GPU rendering
- `av_cast/examples/android/miracast_demo/` — Minimal Android demo APK (`MiracastSinkDemo.apk`)

## Building & Testing

### Linux (x64)

```bash
./buildtools/linux64/gn gen out/Default_avcast --root-target="//av_cast:default"
./third_party/ninja/ninja -C out/Default_avcast av_cast:default

# Run unit tests
./out/Default_avcast/miracast_unittests

# Run Linux Sink CLI (requires running wpa_supplicant P2P socket, or use --direct <ip:port>)
./out/Default_avcast/miracast_sink_cli --ctrl-path /run/wpa_supplicant/wlan0 --dump-ts /tmp/cast.ts
```

### Android (arm64)

```bash
mkdir -p out/Debug_arm64_avcast
printf 'target_os = "android"\ntarget_cpu = "arm64"\n' > out/Debug_arm64_avcast/args.gn
./buildtools/linux64/gn gen out/Debug_arm64_avcast --root-target="//av_cast:default"
autoninja -C out/Debug_arm64_avcast av_cast:default
# APK outputs:
#   out/Debug_arm64_avcast/apks/AveCast.apk
#   out/Debug_arm64_avcast/apks/MiracastSinkDemo.apk
```

## Verification Scope

- **Automated unit tests (`miracast_unittests`)**: WFD Device Info TLV serialization/parsing, WFD M3/M4/M5/M13 parameter & RTSP header parsing, incremental RTSP TCP framing, full WFD M1→M2→M3→M4→M5→M6→M7→M16→M13→M8 session state machine, TCP connect retries, M16 keep-alive timeout, `MiracastSink` end-to-end orchestration with fake Wi-Fi P2P + RTSP transport, loopback TCP RTSP session, and loopback UDP RTP depacketization + sequence loss detection.
- **Physical Wi-Fi Direct / Miracast hardware casting**: Requires running `miracast_sink_cli` with a real P2P-capable Wi-Fi interface + `wpa_supplicant` or installing `MiracastSinkDemo.apk` on an Android device (and a Miracast Source such as an Android phone or Windows PC).
