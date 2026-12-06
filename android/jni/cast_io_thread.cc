/*
 * cast_io_thread.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/android/jni/cast_io_thread.h"

#include <memory>
#include <mutex>

#include "base/logging.h"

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

base::net::mdns::MdnsManager* GetSharedCastMdnsManager() {
  static std::once_flag once;
  // Intentionally leaked process-lifetime mDNS manager shared across services.
  static base::net::mdns::MdnsManager* shared = nullptr;
  std::call_once(once, []() {
    base::net::mdns::MdnsManagerConfig cfg;
    cfg.io_thread = GetSharedCastIoThread();
    auto manager = base::net::mdns::MdnsManager::Create(cfg);
    if (manager) {
      const auto err = manager->Initialize();
      if (err == base::net::mdns::MdnsError::kOk) {
        shared = manager.release();
      } else {
        AVE_LOG(LS_WARNING) << "GetSharedCastMdnsManager: Initialize failed ("
                            << static_cast<int>(err) << ")";
      }
    }
  });
  return shared;
}

}  // namespace jni
}  // namespace ave
