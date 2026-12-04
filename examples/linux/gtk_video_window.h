/*
 * gtk_video_window.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_EXAMPLES_LINUX_GTK_VIDEO_WINDOW_H_
#define AV_CAST_EXAMPLES_LINUX_GTK_VIDEO_WINDOW_H_

#include <atomic>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "media/foundation/media_frame.h"
#include "media/video/video_render.h"

struct _GtkWidget;
struct _cairo;
struct _GdkEventKey;

namespace ave {
namespace cast {
namespace miracast {

// Thread-safe Linux GTK3 video window implementing media::VideoRender.
// Converts incoming YUV420P (I420) frames to ARGB/RGB24 via libyuv and
// draws them aspect-ratio-preserved inside a resizable GTK3 window.
class GtkVideoWindow {
 public:
  explicit GtkVideoWindow(std::string title = "AVE Miracast Sink",
                          std::string dump_yuv_path = "");
  ~GtkVideoWindow();

  GtkVideoWindow(const GtkVideoWindow&) = delete;
  GtkVideoWindow& operator=(const GtkVideoWindow&) = delete;

  // Attempts to initialize GTK3 (returns false on headless terminals without
  // a working Wayland/X11 display).
  static bool TryInitGtk(int* argc, char*** argv);

  // Creates and shows the top-level window (must be called on the GTK main
  // thread after TryInitGtk succeeds).
  bool Create(std::function<void()> on_closed = nullptr);

  // Runs gtk_main() until the window is closed or RequestQuit() is called.
  void RunMainLoop();

  // Thread-safe: asks the GTK main loop to exit and closes the window.
  void RequestQuit();

  // Thread-safe: updates the status overlay shown before video arrives and the
  // window title subtitle.
  void SetStatusText(std::string status);

  // Returns the media::VideoRender to inject into MiracastConfig/MiracastSink.
  std::shared_ptr<media::VideoRender> video_render() const;

  uint64_t rendered_frame_count() const;

 private:
  class RenderSink;

  void SubmitFrame(const std::shared_ptr<media::MediaFrame>& frame);
  void OnRedrawIdle();
  void OnDraw(_GtkWidget* widget, _cairo* cr);
  void OnWindowDelete();
  bool OnKeyPress(_GdkEventKey* key);

  static int RedrawIdleCallback(void* user_data);
  static int QuitIdleCallback(void* user_data);
  static int DrawCallback(_GtkWidget* widget, _cairo* cr, void* user_data);
  static int DeleteCallback(_GtkWidget* widget, void* event, void* user_data);
  static int KeyPressCallback(_GtkWidget* widget,
                              _GdkEventKey* key,
                              void* user_data);

  std::string title_;
  std::string dump_yuv_path_;
  std::function<void()> on_closed_;

  _GtkWidget* window_ = nullptr;
  _GtkWidget* draw_area_ = nullptr;

  std::shared_ptr<RenderSink> render_sink_;

  mutable std::mutex frame_mutex_;
  std::vector<uint8_t> argb_buffer_;
  int frame_width_ = 0;
  int frame_height_ = 0;
  uint64_t frame_count_ = 0;
  std::string status_text_ = "Waiting for Miracast video...";
  std::ofstream yuv_file_;

  // Scratch copy used only on the GTK main thread inside OnDraw().
  std::vector<uint8_t> draw_buffer_;
  int draw_width_ = 0;
  int draw_height_ = 0;

  std::atomic<bool> redraw_scheduled_{false};
  std::atomic<bool> quit_requested_{false};
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_EXAMPLES_LINUX_GTK_VIDEO_WINDOW_H_
