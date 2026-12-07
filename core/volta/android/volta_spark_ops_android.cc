// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "core/volta/android/volta_spark_ops_android.h"

#if defined(OS_ANDROID) || defined(__ANDROID__)

#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include "base/include/log/logging.h"
#include "core/base/android/android_jni.h"
#include "core/volta/volta_spark_ops.h"

namespace lynx {
namespace volta {
namespace {

constexpr int kMaxMarshalDepth = 16;

jclass g_bridge_cls = nullptr;
jclass g_handler_cls = nullptr;
jclass g_object_cls = nullptr;
jclass g_boolean_cls = nullptr;
jclass g_integer_cls = nullptr;
jclass g_long_cls = nullptr;
jclass g_double_cls = nullptr;
jclass g_float_cls = nullptr;
jclass g_number_cls = nullptr;
jclass g_string_cls = nullptr;
jclass g_throwable_cls = nullptr;
jclass g_byte_array_cls = nullptr;
jclass g_object_array_cls = nullptr;

jmethodID g_handler_op_mid = nullptr;
jmethodID g_handler_call_sync_mid = nullptr;
jmethodID g_handler_call_async_mid = nullptr;

jmethodID g_boolean_value_of_mid = nullptr;
jmethodID g_boolean_value_mid = nullptr;
jmethodID g_integer_value_of_mid = nullptr;
jmethodID g_double_value_of_mid = nullptr;
jmethodID g_number_int_value_mid = nullptr;
jmethodID g_number_long_value_mid = nullptr;
jmethodID g_number_double_value_mid = nullptr;
jmethodID g_throwable_get_message_mid = nullptr;

std::mutex g_handler_mutex;
jobject g_host_handler = nullptr;

// Standard UTF-8 -> UTF-16 (avoids JNI Modified UTF-8 issues with emojis/NUL).
std::vector<jchar> Utf8ToUtf16(const uint8_t* data, size_t len) {
  std::vector<jchar> out;
  out.reserve(len);
  size_t i = 0;
  while (i < len) {
    uint32_t cp = 0;
    uint8_t c = data[i];
    if (c < 0x80) {
      cp = c;
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
      cp = ((c & 0x1FU) << 6) | (data[i + 1] & 0x3FU);
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
      cp = ((c & 0x0FU) << 12) | ((data[i + 1] & 0x3FU) << 6) |
           (data[i + 2] & 0x3FU);
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
      cp = ((c & 0x07U) << 18) | ((data[i + 1] & 0x3FU) << 12) |
           ((data[i + 2] & 0x3FU) << 6) | (data[i + 3] & 0x3FU);
      i += 4;
    } else {
      cp = 0xFFFD;
      i += 1;
    }
    if (cp <= 0xFFFF) {
      out.push_back(static_cast<jchar>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<jchar>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<jchar>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

// Standard UTF-16 -> UTF-8.
std::string Utf16ToUtf8(const jchar* chars, jsize len) {
  std::string out;
  out.reserve(static_cast<size_t>(len));
  jsize i = 0;
  while (i < len) {
    uint32_t cp = chars[i++];
    if (cp >= 0xD800 && cp <= 0xDBFF && i < len) {
      uint32_t low = chars[i];
      if (low >= 0xDC00 && low <= 0xDFFF) {
        ++i;
        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
      }
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

std::string JStringToUtf8(JNIEnv* env, jstring jstr) {
  if (jstr == nullptr) {
    return {};
  }
  jsize len = env->GetStringLength(jstr);
  if (len <= 0) {
    return {};
  }
  const jchar* chars = env->GetStringChars(jstr, nullptr);
  if (chars == nullptr) {
    return {};
  }
  std::string result = Utf16ToUtf8(chars, len);
  env->ReleaseStringChars(jstr, chars);
  return result;
}

jstring Utf8ToJString(JNIEnv* env, const uint8_t* ptr, uint32_t len) {
  if (ptr == nullptr || len == 0) {
    return env->NewString(nullptr, 0);
  }
  std::vector<jchar> utf16 = Utf8ToUtf16(ptr, len);
  return env->NewString(utf16.data(), static_cast<jsize>(utf16.size()));
}

jobject VoltaValToJObject(JNIEnv* env, const volta_val_t& val, int depth = 0) {
  switch (val.tag) {
    case VOLTA_VAL_NULL:
      return nullptr;
    case VOLTA_VAL_BOOL:
      return env->CallStaticObjectMethod(
          g_boolean_cls, g_boolean_value_of_mid,
          val.u.i32 != 0 ? JNI_TRUE : JNI_FALSE);
    case VOLTA_VAL_I32:
      return env->CallStaticObjectMethod(g_integer_cls, g_integer_value_of_mid,
                                         static_cast<jint>(val.u.i32));
    case VOLTA_VAL_F64:
      return env->CallStaticObjectMethod(g_double_cls, g_double_value_of_mid,
                                         static_cast<jdouble>(val.u.f64));
    case VOLTA_VAL_UTF8:
      return Utf8ToJString(env, val.u.ptr, val.len);
    case VOLTA_VAL_BYTES: {
      jsize len = static_cast<jsize>(val.len);
      jbyteArray arr = env->NewByteArray(len);
      if (arr != nullptr && len > 0 && val.u.ptr != nullptr) {
        env->SetByteArrayRegion(arr, 0, len,
                                reinterpret_cast<const jbyte*>(val.u.ptr));
      }
      return arr;
    }
    case VOLTA_VAL_TUPLE: {
      if (depth >= kMaxMarshalDepth) {
        return nullptr;
      }
      jsize len = static_cast<jsize>(val.len);
      jobjectArray arr = env->NewObjectArray(len, g_object_cls, nullptr);
      if (arr == nullptr) {
        return nullptr;
      }
      for (jsize i = 0; i < len; ++i) {
        jobject elem = VoltaValToJObject(env, val.u.items[i], depth + 1);
        env->SetObjectArrayElement(arr, i, elem);
        if (elem != nullptr) {
          env->DeleteLocalRef(elem);
        }
      }
      return arr;
    }
    default:
      return nullptr;
  }
}

jobjectArray BuildArgsArray(JNIEnv* env, const volta_val_t* argv,
                            uint32_t argc) {
  jobjectArray arr =
      env->NewObjectArray(static_cast<jsize>(argc), g_object_cls, nullptr);
  if (arr == nullptr) {
    return nullptr;
  }
  for (uint32_t i = 0; i < argc; ++i) {
    jobject elem = VoltaValToJObject(env, argv[i], 0);
    env->SetObjectArrayElement(arr, static_cast<jsize>(i), elem);
    if (elem != nullptr) {
      env->DeleteLocalRef(elem);
    }
  }
  return arr;
}

// Heap-allocated volta_val_t ownership for `call_sync` return values.
void ReleaseHeapVoltaVal(volta_val_t* val) {
  if (val == nullptr) {
    return;
  }
  switch (val->tag) {
    case VOLTA_VAL_UTF8:
    case VOLTA_VAL_BYTES:
      delete[] val->u.ptr;
      val->u.ptr = nullptr;
      val->len = 0;
      break;
    case VOLTA_VAL_TUPLE:
      if (val->u.items != nullptr) {
        volta_val_t* items = const_cast<volta_val_t*>(val->u.items);
        for (uint32_t i = 0; i < val->len; ++i) {
          ReleaseHeapVoltaVal(&items[i]);
        }
        delete[] items;
        val->u.items = nullptr;
        val->len = 0;
      }
      break;
    default:
      break;
  }
  val->tag = VOLTA_VAL_NULL;
}

bool JObjectToHeapVoltaVal(JNIEnv* env, jobject obj, volta_val_t* out,
                           int depth = 0) {
  *out = volta_val_t{};
  out->tag = VOLTA_VAL_NULL;
  if (obj == nullptr || depth >= kMaxMarshalDepth) {
    return false;
  }

  if (env->IsInstanceOf(obj, g_boolean_cls)) {
    out->tag = VOLTA_VAL_BOOL;
    out->u.i32 = env->CallBooleanMethod(obj, g_boolean_value_mid) ? 1 : 0;
    return false;
  }
  if (env->IsInstanceOf(obj, g_integer_cls)) {
    out->tag = VOLTA_VAL_I32;
    out->u.i32 = static_cast<int32_t>(
        env->CallIntMethod(obj, g_number_int_value_mid));
    return false;
  }
  if (env->IsInstanceOf(obj, g_long_cls)) {
    jlong v = env->CallLongMethod(obj, g_number_long_value_mid);
    if (v >= std::numeric_limits<int32_t>::min() &&
        v <= std::numeric_limits<int32_t>::max()) {
      out->tag = VOLTA_VAL_I32;
      out->u.i32 = static_cast<int32_t>(v);
    } else {
      out->tag = VOLTA_VAL_F64;
      out->u.f64 = static_cast<double>(v);
    }
    return false;
  }
  if (env->IsInstanceOf(obj, g_double_cls) ||
      env->IsInstanceOf(obj, g_float_cls) ||
      env->IsInstanceOf(obj, g_number_cls)) {
    out->tag = VOLTA_VAL_F64;
    out->u.f64 =
        static_cast<double>(env->CallDoubleMethod(obj, g_number_double_value_mid));
    return false;
  }
  if (env->IsInstanceOf(obj, g_string_cls)) {
    std::string utf8 = JStringToUtf8(env, static_cast<jstring>(obj));
    uint8_t* buf = nullptr;
    if (!utf8.empty()) {
      buf = new uint8_t[utf8.size()];
      std::memcpy(buf, utf8.data(), utf8.size());
    }
    out->tag = VOLTA_VAL_UTF8;
    out->len = static_cast<uint32_t>(utf8.size());
    out->u.ptr = buf;
    return buf != nullptr;
  }
  if (env->IsInstanceOf(obj, g_byte_array_cls)) {
    jbyteArray barr = static_cast<jbyteArray>(obj);
    jsize len = env->GetArrayLength(barr);
    uint8_t* buf = nullptr;
    if (len > 0) {
      buf = new uint8_t[static_cast<size_t>(len)];
      env->GetByteArrayRegion(barr, 0, len, reinterpret_cast<jbyte*>(buf));
    }
    out->tag = VOLTA_VAL_BYTES;
    out->len = static_cast<uint32_t>(len > 0 ? len : 0);
    out->u.ptr = buf;
    return buf != nullptr;
  }
  if (env->IsInstanceOf(obj, g_object_array_cls)) {
    jobjectArray oarr = static_cast<jobjectArray>(obj);
    jsize len = env->GetArrayLength(oarr);
    out->tag = VOLTA_VAL_TUPLE;
    out->len = static_cast<uint32_t>(len > 0 ? len : 0);
    if (len > 0) {
      volta_val_t* items = new volta_val_t[static_cast<size_t>(len)];
      for (jsize i = 0; i < len; ++i) {
        jobject elem = env->GetObjectArrayElement(oarr, i);
        JObjectToHeapVoltaVal(env, elem, &items[i], depth + 1);
        if (elem != nullptr) {
          env->DeleteLocalRef(elem);
        }
      }
      out->u.items = items;
      return true;
    }
    return false;
  }

  return false;
}

// Stack-scoped arena for Java -> C++ marshaling in resolveAsync & emitStream.
struct JniValArena {
  std::deque<std::string> strings;
  std::deque<std::vector<uint8_t>> byte_bufs;
  std::deque<std::vector<volta_val_t>> tuples;

  volta_val_t Convert(JNIEnv* env, jobject obj, int depth = 0) {
    volta_val_t out{};
    out.tag = VOLTA_VAL_NULL;
    if (obj == nullptr || depth >= kMaxMarshalDepth) {
      return out;
    }
    if (env->IsInstanceOf(obj, g_boolean_cls)) {
      out.tag = VOLTA_VAL_BOOL;
      out.u.i32 = env->CallBooleanMethod(obj, g_boolean_value_mid) ? 1 : 0;
      return out;
    }
    if (env->IsInstanceOf(obj, g_integer_cls)) {
      out.tag = VOLTA_VAL_I32;
      out.u.i32 = static_cast<int32_t>(
          env->CallIntMethod(obj, g_number_int_value_mid));
      return out;
    }
    if (env->IsInstanceOf(obj, g_long_cls)) {
      jlong v = env->CallLongMethod(obj, g_number_long_value_mid);
      if (v >= std::numeric_limits<int32_t>::min() &&
          v <= std::numeric_limits<int32_t>::max()) {
        out.tag = VOLTA_VAL_I32;
        out.u.i32 = static_cast<int32_t>(v);
      } else {
        out.tag = VOLTA_VAL_F64;
        out.u.f64 = static_cast<double>(v);
      }
      return out;
    }
    if (env->IsInstanceOf(obj, g_double_cls) ||
        env->IsInstanceOf(obj, g_float_cls) ||
        env->IsInstanceOf(obj, g_number_cls)) {
      out.tag = VOLTA_VAL_F64;
      out.u.f64 = static_cast<double>(
          env->CallDoubleMethod(obj, g_number_double_value_mid));
      return out;
    }
    if (env->IsInstanceOf(obj, g_string_cls)) {
      strings.push_back(JStringToUtf8(env, static_cast<jstring>(obj)));
      const std::string& s = strings.back();
      out.tag = VOLTA_VAL_UTF8;
      out.len = static_cast<uint32_t>(s.size());
      out.u.ptr = reinterpret_cast<const uint8_t*>(s.data());
      return out;
    }
    if (env->IsInstanceOf(obj, g_byte_array_cls)) {
      jbyteArray barr = static_cast<jbyteArray>(obj);
      jsize len = env->GetArrayLength(barr);
      byte_bufs.emplace_back(static_cast<size_t>(len > 0 ? len : 0));
      auto& buf = byte_bufs.back();
      if (len > 0) {
        env->GetByteArrayRegion(barr, 0, len,
                                reinterpret_cast<jbyte*>(buf.data()));
      }
      out.tag = VOLTA_VAL_BYTES;
      out.len = static_cast<uint32_t>(buf.size());
      out.u.ptr = buf.data();
      return out;
    }
    if (env->IsInstanceOf(obj, g_object_array_cls)) {
      jobjectArray oarr = static_cast<jobjectArray>(obj);
      jsize len = env->GetArrayLength(oarr);
      std::vector<volta_val_t> items;
      if (len > 0) {
        items.reserve(static_cast<size_t>(len));
        for (jsize i = 0; i < len; ++i) {
          jobject elem = env->GetObjectArrayElement(oarr, i);
          items.push_back(Convert(env, elem, depth + 1));
          if (elem != nullptr) {
            env->DeleteLocalRef(elem);
          }
        }
      }
      tuples.push_back(std::move(items));
      const auto& stored = tuples.back();
      out.tag = VOLTA_VAL_TUPLE;
      out.len = static_cast<uint32_t>(stored.size());
      out.u.items = stored.data();
      return out;
    }
    return out;
  }
};

std::string ConsumeJniExceptionMessage(JNIEnv* env) {
  jthrowable exc = env->ExceptionOccurred();
  env->ExceptionClear();
  if (exc == nullptr) {
    return "Volta Android host exception";
  }
  std::string msg = "Volta Android host exception";
  if (g_throwable_get_message_mid != nullptr) {
    jstring jmsg = static_cast<jstring>(
        env->CallObjectMethod(exc, g_throwable_get_message_mid));
    if (env->ExceptionCheck()) {
      env->ExceptionClear();
    } else if (jmsg != nullptr) {
      msg = JStringToUtf8(env, jmsg);
      env->DeleteLocalRef(jmsg);
    }
  }
  env->DeleteLocalRef(exc);
  return msg;
}

jobject AcquireLocalHandler(JNIEnv* env) {
  std::lock_guard<std::mutex> lock(g_handler_mutex);
  if (g_host_handler == nullptr) {
    return nullptr;
  }
  return env->NewLocalRef(g_host_handler);
}

int32_t AndroidHostOp(int32_t instance_id, int32_t op_id, int32_t a0,
                      int32_t a1, int32_t a2, int32_t a3) {
  JNIEnv* env = base::android::AttachCurrentThread();
  if (env == nullptr || g_handler_op_mid == nullptr) {
    return 0;
  }
  base::android::JniLocalScope local_scope(env, 16);
  jobject handler = AcquireLocalHandler(env);
  if (handler == nullptr) {
    return 0;
  }
  jint rc = env->CallIntMethod(handler, g_handler_op_mid,
                               static_cast<jint>(instance_id),
                               static_cast<jint>(op_id), static_cast<jint>(a0),
                               static_cast<jint>(a1), static_cast<jint>(a2),
                               static_cast<jint>(a3));
  env->DeleteLocalRef(handler);
  if (env->ExceptionCheck()) {
    std::string err = ConsumeJniExceptionMessage(env);
    LOGE("VoltaSparkBridge.op threw: " << err);
    return -1;
  }
  return static_cast<int32_t>(rc);
}

int32_t AndroidHostCallSync(int32_t instance_id, int32_t op_id,
                            const volta_val_t* argv, uint32_t argc,
                            volta_val_t* out_ret,
                            volta_release_val_fn* out_release) {
  JNIEnv* env = base::android::AttachCurrentThread();
  if (env == nullptr || g_handler_call_sync_mid == nullptr) {
    return 0;
  }
  base::android::JniLocalScope local_scope(env, 64);
  jobject handler = AcquireLocalHandler(env);
  if (handler == nullptr) {
    return 0;
  }
  jobjectArray jargs = BuildArgsArray(env, argv, argc);
  jobject jret = env->CallObjectMethod(handler, g_handler_call_sync_mid,
                                       static_cast<jint>(instance_id),
                                       static_cast<jint>(op_id), jargs);
  if (jargs != nullptr) {
    env->DeleteLocalRef(jargs);
  }
  env->DeleteLocalRef(handler);

  if (env->ExceptionCheck()) {
    std::string err = ConsumeJniExceptionMessage(env);
    uint8_t* buf = nullptr;
    if (!err.empty()) {
      buf = new uint8_t[err.size()];
      std::memcpy(buf, err.data(), err.size());
    }
    out_ret->tag = VOLTA_VAL_UTF8;
    out_ret->len = static_cast<uint32_t>(err.size());
    out_ret->u.ptr = buf;
    if (buf != nullptr && out_release != nullptr) {
      *out_release = &ReleaseHeapVoltaVal;
    }
    return -1;
  }

  bool needs_release = JObjectToHeapVoltaVal(env, jret, out_ret, 0);
  if (jret != nullptr) {
    env->DeleteLocalRef(jret);
  }
  if (needs_release && out_release != nullptr) {
    *out_release = &ReleaseHeapVoltaVal;
  }
  return 0;
}

void AndroidHostCallAsync(int32_t instance_id, int32_t op_id,
                          const volta_val_t* argv, uint32_t argc,
                          void* promise_ctx, volta_async_resolve_fn complete) {
  JNIEnv* env = base::android::AttachCurrentThread();
  if (env == nullptr || g_handler_call_async_mid == nullptr) {
    if (complete != nullptr) {
      volta_val_t err{};
      const char* msg = "Volta Android JNI unavailable";
      err.tag = VOLTA_VAL_UTF8;
      err.len = static_cast<uint32_t>(std::strlen(msg));
      err.u.ptr = reinterpret_cast<const uint8_t*>(msg);
      complete(promise_ctx, -1, &err);
    }
    return;
  }
  base::android::JniLocalScope local_scope(env, 64);
  jobject handler = AcquireLocalHandler(env);
  if (handler == nullptr) {
    if (complete != nullptr) {
      volta_val_t err{};
      const char* msg = "Volta Android host handler not set";
      err.tag = VOLTA_VAL_UTF8;
      err.len = static_cast<uint32_t>(std::strlen(msg));
      err.u.ptr = reinterpret_cast<const uint8_t*>(msg);
      complete(promise_ctx, -1, &err);
    }
    return;
  }
  jobjectArray jargs = BuildArgsArray(env, argv, argc);
  jlong promise_handle =
      static_cast<jlong>(reinterpret_cast<uintptr_t>(promise_ctx));
  env->CallVoidMethod(handler, g_handler_call_async_mid,
                      static_cast<jint>(instance_id), static_cast<jint>(op_id),
                      jargs, promise_handle);
  if (jargs != nullptr) {
    env->DeleteLocalRef(jargs);
  }
  env->DeleteLocalRef(handler);

  if (env->ExceptionCheck()) {
    std::string err_msg = ConsumeJniExceptionMessage(env);
    if (complete != nullptr) {
      volta_val_t err{};
      err.tag = VOLTA_VAL_UTF8;
      err.len = static_cast<uint32_t>(err_msg.size());
      err.u.ptr = reinterpret_cast<const uint8_t*>(err_msg.data());
      complete(promise_ctx, -1, &err);
    }
  }
}

const volta_host_vtable_t kAndroidVTable = {
    &AndroidHostOp,
    &AndroidHostCallSync,
    &AndroidHostCallAsync,
};

void NativeSetHostHandler(JNIEnv* env, jclass /*clazz*/, jobject handler) {
  jobject new_ref = handler != nullptr ? env->NewGlobalRef(handler) : nullptr;
  jobject old_ref = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_handler_mutex);
    old_ref = g_host_handler;
    g_host_handler = new_ref;
  }
  if (old_ref != nullptr) {
    env->DeleteGlobalRef(old_ref);
  }
  volta_set_host_vtable(new_ref != nullptr ? &kAndroidVTable : nullptr);
}

void NativeResolveAsync(JNIEnv* env, jclass /*clazz*/, jlong promise_handle,
                        jint status_code, jobject result_or_error) {
  base::android::JniLocalScope local_scope(env, 64);
  JniValArena arena;
  volta_val_t val = arena.Convert(env, result_or_error, 0);
  void* promise_ctx =
      reinterpret_cast<void*>(static_cast<uintptr_t>(promise_handle));
  volta_complete_async(promise_ctx, static_cast<int32_t>(status_code), &val);
}

jint NativeEmitStream(JNIEnv* env, jclass /*clazz*/, jint instance_id,
                      jint evt_code, jobjectArray payload) {
  base::android::JniLocalScope local_scope(env, 64);
  JniValArena arena;
  std::vector<volta_val_t> items;
  if (payload != nullptr) {
    jsize len = env->GetArrayLength(payload);
    if (len > 0) {
      items.reserve(static_cast<size_t>(len));
      for (jsize i = 0; i < len; ++i) {
        jobject elem = env->GetObjectArrayElement(payload, i);
        items.push_back(arena.Convert(env, elem, 0));
        if (elem != nullptr) {
          env->DeleteLocalRef(elem);
        }
      }
    }
  }
  return static_cast<jint>(volta_emit_stream_event(
      static_cast<int32_t>(instance_id), static_cast<int32_t>(evt_code),
      items.empty() ? nullptr : items.data(),
      static_cast<uint32_t>(items.size())));
}

jclass CacheGlobalClass(JNIEnv* env, const char* name) {
  jclass local = env->FindClass(name);
  if (local == nullptr) {
    env->ExceptionClear();
    LOGE("VoltaSparkOps failed to find JNI class: " << name);
    return nullptr;
  }
  jclass global = static_cast<jclass>(env->NewGlobalRef(local));
  env->DeleteLocalRef(local);
  return global;
}

}  // namespace

bool RegisterJNIForVoltaSparkOps(JNIEnv* env) {
  if (env == nullptr) {
    return false;
  }

  g_bridge_cls = CacheGlobalClass(env, "com/lynx/tasm/volta/VoltaSparkBridge");
  g_handler_cls = CacheGlobalClass(
      env, "com/lynx/tasm/volta/VoltaSparkBridge$VoltaHostHandler");
  g_object_cls = CacheGlobalClass(env, "java/lang/Object");
  g_boolean_cls = CacheGlobalClass(env, "java/lang/Boolean");
  g_integer_cls = CacheGlobalClass(env, "java/lang/Integer");
  g_long_cls = CacheGlobalClass(env, "java/lang/Long");
  g_double_cls = CacheGlobalClass(env, "java/lang/Double");
  g_float_cls = CacheGlobalClass(env, "java/lang/Float");
  g_number_cls = CacheGlobalClass(env, "java/lang/Number");
  g_string_cls = CacheGlobalClass(env, "java/lang/String");
  g_throwable_cls = CacheGlobalClass(env, "java/lang/Throwable");
  g_byte_array_cls = CacheGlobalClass(env, "[B");
  g_object_array_cls = CacheGlobalClass(env, "[Ljava/lang/Object;");

  if (g_bridge_cls == nullptr || g_handler_cls == nullptr ||
      g_object_cls == nullptr || g_boolean_cls == nullptr ||
      g_integer_cls == nullptr || g_long_cls == nullptr ||
      g_double_cls == nullptr || g_float_cls == nullptr ||
      g_number_cls == nullptr || g_string_cls == nullptr ||
      g_throwable_cls == nullptr || g_byte_array_cls == nullptr ||
      g_object_array_cls == nullptr) {
    return false;
  }

  g_handler_op_mid = env->GetMethodID(g_handler_cls, "op", "(IIIIII)I");
  g_handler_call_sync_mid = env->GetMethodID(
      g_handler_cls, "callSync", "(II[Ljava/lang/Object;)Ljava/lang/Object;");
  g_handler_call_async_mid = env->GetMethodID(
      g_handler_cls, "callAsync", "(II[Ljava/lang/Object;J)V");

  g_boolean_value_of_mid = env->GetStaticMethodID(
      g_boolean_cls, "valueOf", "(Z)Ljava/lang/Boolean;");
  g_boolean_value_mid = env->GetMethodID(g_boolean_cls, "booleanValue", "()Z");
  g_integer_value_of_mid = env->GetStaticMethodID(
      g_integer_cls, "valueOf", "(I)Ljava/lang/Integer;");
  g_double_value_of_mid =
      env->GetStaticMethodID(g_double_cls, "valueOf", "(D)Ljava/lang/Double;");
  g_number_int_value_mid = env->GetMethodID(g_number_cls, "intValue", "()I");
  g_number_long_value_mid = env->GetMethodID(g_number_cls, "longValue", "()J");
  g_number_double_value_mid =
      env->GetMethodID(g_number_cls, "doubleValue", "()D");
  g_throwable_get_message_mid = env->GetMethodID(
      g_throwable_cls, "getMessage", "()Ljava/lang/String;");

  if (g_handler_op_mid == nullptr || g_handler_call_sync_mid == nullptr ||
      g_handler_call_async_mid == nullptr ||
      g_boolean_value_of_mid == nullptr || g_boolean_value_mid == nullptr ||
      g_integer_value_of_mid == nullptr || g_double_value_of_mid == nullptr ||
      g_number_int_value_mid == nullptr || g_number_long_value_mid == nullptr ||
      g_number_double_value_mid == nullptr ||
      g_throwable_get_message_mid == nullptr) {
    env->ExceptionClear();
    return false;
  }

  static const JNINativeMethod kMethods[] = {
      {"nativeSetHostHandler",
       "(Lcom/lynx/tasm/volta/VoltaSparkBridge$VoltaHostHandler;)V",
       reinterpret_cast<void*>(&NativeSetHostHandler)},
      {"nativeResolveAsync", "(JILjava/lang/Object;)V",
       reinterpret_cast<void*>(&NativeResolveAsync)},
      {"nativeEmitStream", "(II[Ljava/lang/Object;)I",
       reinterpret_cast<void*>(&NativeEmitStream)},
  };

  if (env->RegisterNatives(g_bridge_cls, kMethods,
                           static_cast<jint>(sizeof(kMethods) /
                                             sizeof(kMethods[0]))) != 0) {
    env->ExceptionClear();
    LOGE("VoltaSparkOps failed to RegisterNatives on VoltaSparkBridge");
    return false;
  }
  return true;
}

}  // namespace volta
}  // namespace lynx

#endif  // defined(OS_ANDROID) || defined(__ANDROID__)
