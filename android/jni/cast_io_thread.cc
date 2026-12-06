/*
 * cast_io_thread.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/android/jni/cast_io_thread.h"

#include <memory>
#include <mutex>

namespace ave {
namespace jni {

base::net::SocketThread* GetSharedCastIoThread() {
  static std::once_flag once;
  // Intentionally leaked process-lifetime reactor shared across all sinks.
  static base::net::SocketThread* shared = nullptr;
  std::call_once(once, []() {
    auto* thread = new base::net::SocketThread();
    thread->Start();
    shared = thread;
  });
  return shared;
}

}  // namespace jni
}  // namespace ave
