// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef CORE_VOLTA_ANDROID_VOLTA_SPARK_OPS_ANDROID_H_
#define CORE_VOLTA_ANDROID_VOLTA_SPARK_OPS_ANDROID_H_

#include <jni.h>

namespace lynx {
namespace volta {

bool RegisterJNIForVoltaSparkOps(JNIEnv* env);

}  // namespace volta
}  // namespace lynx

#endif  // CORE_VOLTA_ANDROID_VOLTA_SPARK_OPS_ANDROID_H_
