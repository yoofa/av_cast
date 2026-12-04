/*
 * jni_onload.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <jni.h>

#include "base/android/jni/class_loader.h"
#include "base/android/jni/jvm.h"
#include "base/logging.h"

#undef JNIEXPORT
#define JNIEXPORT __attribute__((visibility("default")))

namespace ave {
namespace jni {

extern "C" jint JNIEXPORT JNICALL JNI_OnLoad(JavaVM* jvm, void* /*reserved*/) {
  jint ret = InitGlobalJniVariables(jvm);
  if (ret < 0) {
    return -1;
  }
  InitClassLoader(GetEnv());
  AVE_LOG(LS_INFO) << "MiracastSinkDemo JNI_OnLoad complete";
  return ret;
}

}  // namespace jni
}  // namespace ave
