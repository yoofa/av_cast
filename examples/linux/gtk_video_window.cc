/*
 * gtk_video_window.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/examples/linux/gtk_video_window.h"

#include <gdk/gdkkeysyms.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <utility>

#include "base/logging.h"
#include "third_party/libyuv/include/libyuv/convert_from.h"

namespace ave {
namespace cast {
namespace miracast {

namespace {
constexpr int kDefaultWindowWidth = 960;
constexpr int kDefaultWindowHeight = 540;
}  // namespace

class GtkVideoWindow::RenderSink final : public media::VideoRender {
 public:
  explicit RenderSink(GtkVideoWindow* owner) : owner_(owner) {}

  void Detach() {
    std::scoped_lock lock(mu_);
    owner_ = nullptr;
  }

  void OnFrame(const std::shared_ptr<media::MediaFrame>& frame) override {
    std::scoped_lock lock(mu_);
    if (owner_) {
      owner_->SubmitFrame(frame);
    }
  }

 private:
  std::mutex mu_;
  GtkVideoWindow* owner_;
};

GtkVideoWindow::GtkVideoWindow(std::string title, std::string dump_yuv_path)
    : title_(std::move(title)),
      dump_yuv_path_(std::move(dump_yuv_path)),
      render_sink_(std::make_shared<RenderSink>(this)) {
  if (!dump_yuv_path_.empty()) {
    yuv_file_.open(dump_yuv_path_, std::ios::binary | std::ios::trunc);
    if (yuv_file_.is_open()) {
      std::cout << "[sink] dumping decoded YUV420P frames to " << dump_yuv_path_
                << std::endl;
    } else {
      std::cerr << "[sink] failed to open YUV dump file: " << dump_yuv_path_
                << std::endl;
    }
  }
}

GtkVideoWindow::~GtkVideoWindow() {
  if (render_sink_) {
    render_sink_->Detach();
  }
  std::scoped_lock lock(frame_mutex_);
  if (yuv_file_.is_open()) {
    yuv_file_.close();
  }
}

bool GtkVideoWindow::TryInitGtk(int* argc, char*** argv) {
  return gtk_init_check(argc, argv) != FALSE;
}

bool GtkVideoWindow::Create(std::function<void()> on_closed) {
  on_closed_ = std::move(on_closed);

  window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  if (!window_) {
    return false;
  }

  gtk_window_set_position(GTK_WINDOW(window_), GTK_WIN_POS_CENTER);
  gtk_window_set_default_size(GTK_WINDOW(window_), kDefaultWindowWidth,
                              kDefaultWindowHeight);
  gtk_window_set_title(GTK_WINDOW(window_), title_.c_str());

  draw_area_ = gtk_drawing_area_new();
  gtk_container_add(GTK_CONTAINER(window_), draw_area_);

  g_signal_connect(G_OBJECT(window_), "delete-event",
                   G_CALLBACK(&GtkVideoWindow::DeleteCallback), this);
  g_signal_connect(G_OBJECT(window_), "key-press-event",
                   G_CALLBACK(&GtkVideoWindow::KeyPressCallback), this);
  g_signal_connect(G_OBJECT(draw_area_), "draw",
                   G_CALLBACK(&GtkVideoWindow::DrawCallback), this);

  gtk_widget_show_all(window_);
  return true;
}

void GtkVideoWindow::RunMainLoop() {
  if (!window_) {
    return;
  }
  gtk_main();
  if (window_) {
    gtk_widget_destroy(window_);
    window_ = nullptr;
    draw_area_ = nullptr;
  }
}

void GtkVideoWindow::RequestQuit() {
  if (quit_requested_.exchange(true)) {
    return;
  }
  g_idle_add(&GtkVideoWindow::QuitIdleCallback, this);
}

void GtkVideoWindow::SetStatusText(std::string status) {
  {
    std::scoped_lock lock(frame_mutex_);
    status_text_ = std::move(status);
  }
  if (!quit_requested_.load() && !redraw_scheduled_.exchange(true)) {
    g_idle_add(&GtkVideoWindow::RedrawIdleCallback, this);
  }
}

std::shared_ptr<media::VideoRender> GtkVideoWindow::video_render() const {
  return render_sink_;
}

uint64_t GtkVideoWindow::rendered_frame_count() const {
  std::scoped_lock lock(frame_mutex_);
  return frame_count_;
}

void GtkVideoWindow::SubmitFrame(
    const std::shared_ptr<media::MediaFrame>& frame) {
  if (!frame || frame->size() == 0 || !frame->meta()) {
    return;
  }
  const int width = frame->meta()->width();
  const int height = frame->meta()->height();
  if (width <= 0 || height <= 0) {
    return;
  }
  const int stride =
      frame->meta()->stride() > 0 ? frame->meta()->stride() : width;
  const size_t y_plane_size =
      static_cast<size_t>(stride) * static_cast<size_t>(height);
  const auto uv_stride = static_cast<size_t>((stride + 1) / 2);
  const size_t uv_plane_size =
      uv_stride * static_cast<size_t>((height + 1) / 2);
  if (frame->size() < y_plane_size + 2 * uv_plane_size) {
    return;
  }

  const uint8_t* y_plane = frame->data();
  const uint8_t* u_plane = y_plane + y_plane_size;
  const uint8_t* v_plane = u_plane + uv_plane_size;

  const size_t argb_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  bool size_changed = false;
  uint64_t count = 0;

  {
    std::scoped_lock lock(frame_mutex_);
    if (yuv_file_.is_open()) {
      yuv_file_.write(reinterpret_cast<const char*>(frame->data()),
                      static_cast<std::streamsize>(frame->size()));
    }
    if (width != frame_width_ || height != frame_height_) {
      frame_width_ = width;
      frame_height_ = height;
      argb_buffer_.resize(argb_bytes);
      size_changed = true;
    } else if (argb_buffer_.size() != argb_bytes) {
      argb_buffer_.resize(argb_bytes);
    }

    libyuv::I420ToARGB(y_plane, stride, u_plane, static_cast<int>(uv_stride),
                       v_plane, static_cast<int>(uv_stride),
                       argb_buffer_.data(), width * 4, width, height);
    ++frame_count_;
    count = frame_count_;
  }

  if (count == 1 || size_changed) {
    std::cout << "[render] decoded video frame #" << count << " " << width
              << "x" << height << " (" << frame->size() << " bytes)"
              << std::endl;
  }

  if (!quit_requested_.load() && !redraw_scheduled_.exchange(true)) {
    g_idle_add(&GtkVideoWindow::RedrawIdleCallback, this);
  }
}

void GtkVideoWindow::OnRedrawIdle() {
  redraw_scheduled_.store(false);
  if (quit_requested_.load() || !draw_area_) {
    return;
  }
  gtk_widget_queue_draw(draw_area_);
}

void GtkVideoWindow::OnDraw(_GtkWidget* widget, _cairo* cr) {
  const int alloc_w = gtk_widget_get_allocated_width(widget);
  const int alloc_h = gtk_widget_get_allocated_height(widget);
  if (alloc_w <= 0 || alloc_h <= 0) {
    return;
  }

  std::string status_copy;
  {
    std::scoped_lock lock(frame_mutex_);
    if (!argb_buffer_.empty() && frame_width_ > 0 && frame_height_ > 0) {
      draw_width_ = frame_width_;
      draw_height_ = frame_height_;
      draw_buffer_ = argb_buffer_;
    } else {
      status_copy = status_text_;
    }
  }

  // Dark letterbox background.
  cairo_set_source_rgb(cr, 0.07, 0.07, 0.08);
  cairo_paint(cr);

  if (draw_buffer_.empty() || draw_width_ <= 0 || draw_height_ <= 0) {
    cairo_set_source_rgb(cr, 0.85, 0.85, 0.88);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 18.0);
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, status_copy.c_str(), &ext);
    const double x =
        (static_cast<double>(alloc_w) - ext.width) * 0.5 - ext.x_bearing;
    const double y =
        (static_cast<double>(alloc_h) - ext.height) * 0.5 - ext.y_bearing;
    cairo_move_to(cr, x, y);
    cairo_show_text(cr, status_copy.c_str());
    return;
  }

  const int stride =
      cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, draw_width_);
  cairo_surface_t* surface = cairo_image_surface_create_for_data(
      draw_buffer_.data(), CAIRO_FORMAT_RGB24, draw_width_, draw_height_,
      stride);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return;
  }

  const double scale_x =
      static_cast<double>(alloc_w) / static_cast<double>(draw_width_);
  const double scale_y =
      static_cast<double>(alloc_h) / static_cast<double>(draw_height_);
  const double scale = std::min(scale_x, scale_y);
  const double dst_w = static_cast<double>(draw_width_) * scale;
  const double dst_h = static_cast<double>(draw_height_) * scale;
  const double offset_x = (static_cast<double>(alloc_w) - dst_w) * 0.5;
  const double offset_y = (static_cast<double>(alloc_h) - dst_h) * 0.5;

  cairo_save(cr);
  cairo_translate(cr, offset_x, offset_y);
  cairo_scale(cr, scale, scale);
  cairo_set_source_surface(cr, surface, 0.0, 0.0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
  cairo_paint(cr);
  cairo_restore(cr);

  cairo_surface_destroy(surface);
}

void GtkVideoWindow::OnWindowDelete() {
  quit_requested_.store(true);
  if (on_closed_) {
    on_closed_();
  }
  gtk_main_quit();
}

bool GtkVideoWindow::OnKeyPress(_GdkEventKey* key) {
  if (!key) {
    return false;
  }
  if (key->keyval == GDK_KEY_Escape || key->keyval == GDK_KEY_q) {
    OnWindowDelete();
    return true;
  }
  return false;
}

int GtkVideoWindow::RedrawIdleCallback(void* user_data) {
  static_cast<GtkVideoWindow*>(user_data)->OnRedrawIdle();
  return G_SOURCE_REMOVE;
}

int GtkVideoWindow::QuitIdleCallback(void* /*user_data*/) {
  gtk_main_quit();
  return G_SOURCE_REMOVE;
}

int GtkVideoWindow::DrawCallback(_GtkWidget* widget,
                                 _cairo* cr,
                                 void* user_data) {
  static_cast<GtkVideoWindow*>(user_data)->OnDraw(widget, cr);
  return FALSE;
}

int GtkVideoWindow::DeleteCallback(_GtkWidget* /*widget*/,
                                   void* /*event*/,
                                   void* user_data) {
  static_cast<GtkVideoWindow*>(user_data)->OnWindowDelete();
  return TRUE;
}

int GtkVideoWindow::KeyPressCallback(_GtkWidget* /*widget*/,
                                     _GdkEventKey* key,
                                     void* user_data) {
  return static_cast<GtkVideoWindow*>(user_data)->OnKeyPress(key) ? TRUE
                                                                  : FALSE;
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
