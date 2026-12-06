/*
 * cast_io_thread.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_ANDROID_JNI_CAST_IO_THREAD_H_
#define AV_CAST_ANDROID_JNI_CAST_IO_THREAD_H_

#include "base/net/mdns/mdns_manager.h"
#include "base/net/socket_thread.h"

namespace ave {
namespace jni {

// Returns the process-wide shared network SocketThread used by both
// MiracastSink and AirPlaySink on Android.
base::net::SocketThread* GetSharedCastIoThread();

// Returns the process-wide shared, initialized MdnsManager used by AirPlaySink
// and any other mDNS-based cast/discovery services on Android.
base::net::mdns::MdnsManager* GetSharedCastMdnsManager();

}  // namespace jni
}  // namespace ave

#endif  // AV_CAST_ANDROID_JNI_CAST_IO_THREAD_H_
