// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "core/volta/volta_spark_ops.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <stdlib.h>
#elif defined(__ANDROID__) || defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "base/include/log/logging.h"
#include "core/runtime/js/jsi/jsi.h"
#include "quickjs/include/quickjs.h"
#ifdef OS_IOS
#include "gc/trace-gc.h"
#include "persistent-handle.h"
#else
#include "quickjs/include/persistent-handle.h"
#include "quickjs/include/trace-gc.h"
#endif

namespace lynx {
namespace volta {
namespace {

constexpr size_t kInlineArgCount = 8;
constexpr int kMaxValDepth = 16;
constexpr size_t kMaxCryptoRandomBytes = 65536;

// ---------------------------------------------------------------------------
// Cross-platform CSPRNG & RFC 4122 v4 UUID
// ---------------------------------------------------------------------------

bool FillRandomBytes(uint8_t* out, size_t len) {
  if (len == 0) {
    return true;
  }
  if (out == nullptr) {
    return false;
  }
#if defined(__APPLE__)
  arc4random_buf(out, len);
  return true;
#else
  size_t offset = 0;
#if (defined(__ANDROID__) || defined(__linux__)) && defined(SYS_getrandom)
  while (offset < len) {
    long n = syscall(SYS_getrandom, out + offset, len - offset, 0);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n == -1 && errno == EINTR) {
      continue;
    }
    break;  // Fall back to /dev/urandom if ENOSYS or error.
  }
  if (offset == len) {
    return true;
  }
#endif
#if !defined(_WIN32)
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  while (offset < len) {
    ssize_t n = read(fd, out + offset, len - offset);
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    if (n == -1 && errno == EINTR) {
      continue;
    }
    close(fd);
    return false;
  }
  close(fd);
  return true;
#else
  return false;
#endif
#endif
}

std::string GenerateRandomUUID() {
  uint8_t bytes[16] = {};
  FillRandomBytes(bytes, sizeof(bytes));
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0fU) | 0x40U);
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3fU) | 0x80U);

  static constexpr char kHex[] = "0123456789abcdef";
  char buf[36];
  size_t pos = 0;
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      buf[pos++] = '-';
    }
    buf[pos++] = kHex[(bytes[i] >> 4) & 0x0fU];
    buf[pos++] = kHex[bytes[i] & 0x0fU];
  }
  return std::string(buf, sizeof(buf));
}

// ---------------------------------------------------------------------------
// Owned deep-copy of volta_val_t for cross-thread async & stream delivery
// ---------------------------------------------------------------------------

struct OwnedVoltaVal {
  uint8_t tag = VOLTA_VAL_NULL;
  int32_t i32 = 0;
  double f64 = 0.0;
  std::string utf8;
  std::vector<uint8_t> bytes;
  std::vector<OwnedVoltaVal> items;

  static OwnedVoltaVal CopyFrom(const volta_val_t* src, int depth = 0) {
    OwnedVoltaVal dst;
    if (src == nullptr || depth >= kMaxValDepth) {
      return dst;
    }
    dst.tag = src->tag;
    switch (src->tag) {
      case VOLTA_VAL_NULL:
        break;
      case VOLTA_VAL_BOOL:
      case VOLTA_VAL_I32:
        dst.i32 = src->u.i32;
        break;
      case VOLTA_VAL_F64:
        dst.f64 = src->u.f64;
        break;
      case VOLTA_VAL_UTF8:
        if (src->u.ptr != nullptr && src->len > 0) {
          dst.utf8.assign(reinterpret_cast<const char*>(src->u.ptr), src->len);
        }
        break;
      case VOLTA_VAL_BYTES:
        if (src->u.ptr != nullptr && src->len > 0) {
          dst.bytes.assign(src->u.ptr, src->u.ptr + src->len);
        }
        break;
      case VOLTA_VAL_TUPLE:
        if (src->u.items != nullptr && src->len > 0) {
          dst.items.reserve(src->len);
          for (uint32_t i = 0; i < src->len; ++i) {
            dst.items.push_back(CopyFrom(&src->u.items[i], depth + 1));
          }
        }
        break;
      default:
        dst.tag = VOLTA_VAL_NULL;
        break;
    }
    return dst;
  }
};

// Materializes a temporary `volta_val_t` tree referencing `owned`'s buffers.
volta_val_t BuildView(const OwnedVoltaVal& owned,
                      std::deque<std::vector<volta_val_t>>& arena) {
  volta_val_t out{};
  out.tag = owned.tag;
  switch (owned.tag) {
    case VOLTA_VAL_NULL:
      break;
    case VOLTA_VAL_BOOL:
    case VOLTA_VAL_I32:
      out.u.i32 = owned.i32;
      break;
    case VOLTA_VAL_F64:
      out.u.f64 = owned.f64;
      break;
    case VOLTA_VAL_UTF8:
      out.len = static_cast<uint32_t>(owned.utf8.size());
      out.u.ptr = reinterpret_cast<const uint8_t*>(owned.utf8.data());
      break;
    case VOLTA_VAL_BYTES:
      out.len = static_cast<uint32_t>(owned.bytes.size());
      out.u.ptr = owned.bytes.data();
      break;
    case VOLTA_VAL_TUPLE: {
      if (!owned.items.empty()) {
        std::vector<volta_val_t> children;
        children.reserve(owned.items.size());
        for (const auto& item : owned.items) {
          children.push_back(BuildView(item, arena));
        }
        arena.push_back(std::move(children));
        const auto& stored = arena.back();
        out.len = static_cast<uint32_t>(stored.size());
        out.u.items = stored.data();
      }
      break;
    }
    default:
      out.tag = VOLTA_VAL_NULL;
      break;
  }
  return out;
}

bool IsExactInt32(double d, int32_t* out) {
  if (!std::isfinite(d)) {
    return false;
  }
  if (d == 0.0 && std::signbit(d)) {
    return false;  // Preserve -0.0 as double.
  }
  if (d < static_cast<double>(std::numeric_limits<int32_t>::min()) ||
      d > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    return false;
  }
  int32_t i = static_cast<int32_t>(d);
  if (static_cast<double>(i) != d) {
    return false;
  }
  *out = i;
  return true;
}

// ---------------------------------------------------------------------------
// Global host vtable & context/promise registries
// ---------------------------------------------------------------------------

struct MtsListenerEntry {
  uint64_t id = 0;
  LEPUSContext* ctx = nullptr;
  LEPUSValue fn = LEPUS_UNDEFINED;
  GCPersistent persistent;
  bool is_gc_mode = false;
  bool active = true;

  MtsListenerEntry(uint64_t listener_id, LEPUSContext* c, LEPUSValue func)
      : id(listener_id), ctx(c), is_gc_mode(LEPUS_IsGCMode(c) != 0) {
    if (is_gc_mode) {
      persistent.Reset(c, func);
    } else {
      fn = LEPUS_DupValue(c, func);
    }
  }

  LEPUSValue Get() const { return is_gc_mode ? persistent.Get() : fn; }

  void Release() {
    if (ctx == nullptr) {
      return;
    }
    if (is_gc_mode) {
      persistent.Reset(ctx);
    } else if (!LEPUS_IsUndefined(fn)) {
      LEPUS_FreeValue(ctx, fn);
    }
    fn = LEPUS_UNDEFINED;
    ctx = nullptr;
    active = false;
  }

  ~MtsListenerEntry() { Release(); }

  MtsListenerEntry(const MtsListenerEntry&) = delete;
  MtsListenerEntry& operator=(const MtsListenerEntry&) = delete;
};

struct MtsSparkState {
  LEPUSContext* ctx = nullptr;
  std::atomic<bool> alive{true};
  std::mutex mutex;
  int32_t instance_id = -1;
  fml::RefPtr<fml::TaskRunner> task_runner;
  std::function<void()> flush_cb;
  std::unordered_map<int32_t, std::vector<std::shared_ptr<MtsListenerEntry>>>
      stream_listeners;
};

struct BtsPendingPromise {
  std::shared_ptr<runtime::js::Function> resolve;
  std::shared_ptr<runtime::js::Function> reject;
};

struct BtsListenerEntry {
  uint64_t id = 0;
  std::shared_ptr<runtime::js::Function> fn;
};

struct BtsSparkState {
  runtime::js::Runtime* runtime = nullptr;
  int32_t instance_id = -1;
  std::atomic<bool> alive{true};
  fml::RefPtr<fml::TaskRunner> task_runner;
  std::mutex mutex;
  std::unordered_map<uintptr_t, BtsPendingPromise> pending_promises;
  std::unordered_map<int32_t, std::vector<BtsListenerEntry>> stream_listeners;
};

struct VoltaRegistry {
  std::mutex vtable_mutex;
  volta_host_vtable_t vtable{};
  bool has_vtable = false;

  std::mutex contexts_mutex;
  std::unordered_map<LEPUSContext*, std::shared_ptr<MtsSparkState>>
      mts_contexts;
  std::vector<std::weak_ptr<BtsSparkState>> bts_contexts;
  std::unordered_map<uintptr_t, std::weak_ptr<BtsSparkState>> pending_promises;

  std::atomic<uint64_t> next_listener_id{1};
  std::atomic<uintptr_t> next_promise_handle{1};

  static VoltaRegistry& Instance() {
    static VoltaRegistry* instance = new VoltaRegistry();
    return *instance;
  }

  bool CopyVTable(volta_host_vtable_t* out) {
    std::lock_guard<std::mutex> lock(vtable_mutex);
    if (!has_vtable) {
      return false;
    }
    *out = vtable;
    return true;
  }
};

// ---------------------------------------------------------------------------
// MTS (PrimJS QuickJS) bindings
// ---------------------------------------------------------------------------

LEPUSValue VoltaValToLepus(LEPUSContext* ctx, const volta_val_t& val,
                           int depth = 0) {
  switch (val.tag) {
    case VOLTA_VAL_NULL:
      return LEPUS_NULL;
    case VOLTA_VAL_BOOL:
      return LEPUS_NewBool(ctx, val.u.i32 != 0);
    case VOLTA_VAL_I32:
      return LEPUS_NewInt32(ctx, val.u.i32);
    case VOLTA_VAL_F64:
      return LEPUS_NewFloat64(ctx, val.u.f64);
    case VOLTA_VAL_UTF8: {
      const char* s = val.u.ptr ? reinterpret_cast<const char*>(val.u.ptr) : "";
      return LEPUS_NewStringLen(ctx, s, val.len);
    }
    case VOLTA_VAL_BYTES: {
      const uint8_t empty = 0;
      const uint8_t* ptr =
          (val.u.ptr != nullptr && val.len > 0) ? val.u.ptr : &empty;
      LEPUSValue ab = LEPUS_NewArrayBufferCopy(ctx, ptr, val.len);
      if (LEPUS_IsException(ab)) {
        return ab;
      }
      HandleScope scope(ctx, &ab, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue global = LEPUS_GetGlobalObject(ctx);
      scope.PushHandle(&global, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue ctor = LEPUS_GetPropertyStr(ctx, global, "Uint8Array");
      scope.PushHandle(&ctor, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue result = LEPUS_UNDEFINED;
      if (LEPUS_IsFunction(ctx, ctor)) {
        result = LEPUS_CallConstructor(ctx, ctor, 1, &ab);
      } else {
        result = LEPUS_IsGCMode(ctx) ? ab : LEPUS_DupValue(ctx, ab);
      }
      if (!LEPUS_IsGCMode(ctx)) {
        LEPUS_FreeValue(ctx, ctor);
        LEPUS_FreeValue(ctx, global);
        LEPUS_FreeValue(ctx, ab);
      }
      return result;
    }
    case VOLTA_VAL_TUPLE: {
      if (depth >= kMaxValDepth) {
        return LEPUS_NULL;
      }
      LEPUSValue arr = LEPUS_NewArray(ctx);
      if (LEPUS_IsException(arr)) {
        return arr;
      }
      HandleScope scope(ctx, &arr, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue elem = LEPUS_UNDEFINED;
      scope.PushHandle(&elem, HANDLE_TYPE_LEPUS_VALUE);
      for (uint32_t i = 0; i < val.len; ++i) {
        elem = VoltaValToLepus(ctx, val.u.items[i], depth + 1);
        if (LEPUS_IsException(elem)) {
          if (!LEPUS_IsGCMode(ctx)) {
            LEPUS_FreeValue(ctx, arr);
          }
          return elem;
        }
        LEPUS_SetPropertyUint32(ctx, arr, i, elem);
      }
      return arr;
    }
    default:
      return LEPUS_NULL;
  }
}

LEPUSValue ThrowMtsErrorWithCode(LEPUSContext* ctx, const std::string& msg,
                                 int32_t code) {
  LEPUSValue err = LEPUS_NewError(ctx);
  if (LEPUS_IsException(err)) {
    return err;
  }
  HandleScope scope(ctx, &err, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetPropertyStr(ctx, err, "message",
                       LEPUS_NewStringLen(ctx, msg.data(), msg.size()));
  LEPUS_SetPropertyStr(ctx, err, "code", LEPUS_NewInt32(ctx, code));
  return LEPUS_Throw(ctx, err);
}

std::shared_ptr<MtsSparkState> FindMtsState(LEPUSContext* ctx) {
  auto& reg = VoltaRegistry::Instance();
  std::lock_guard<std::mutex> lock(reg.contexts_mutex);
  auto it = reg.mts_contexts.find(ctx);
  if (it == reg.mts_contexts.end()) {
    return nullptr;
  }
  return it->second;
}

LEPUSValue MtsVoltaOp(LEPUSContext* ctx, LEPUSValueConst /*this_val*/, int argc,
                      LEPUSValueConst* argv) {
  if (argc < 1) {
    return LEPUS_NewInt32(ctx, 0);
  }
  volta_host_vtable_t vt{};
  if (!VoltaRegistry::Instance().CopyVTable(&vt) || vt.op == nullptr) {
    return LEPUS_NewInt32(ctx, 0);
  }
  auto state = FindMtsState(ctx);
  int32_t instance_id = -1;
  if (state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    instance_id = state->instance_id;
  }

  int32_t vals[5] = {0, 0, 0, 0, 0};
  int count = argc < 5 ? argc : 5;
  for (int i = 0; i < count; ++i) {
    if (!LEPUS_IsUndefined(argv[i]) && !LEPUS_IsNull(argv[i])) {
      LEPUS_ToInt32(ctx, &vals[i], argv[i]);
    }
  }
  int32_t rc = vt.op(instance_id, vals[0], vals[1], vals[2], vals[3], vals[4]);
  return LEPUS_NewInt32(ctx, rc);
}

LEPUSValue MtsVoltaCallSync(LEPUSContext* ctx, LEPUSValueConst /*this_val*/,
                            int argc, LEPUSValueConst* argv) {
  if (argc < 1) {
    return LEPUS_ThrowTypeError(ctx, "__volta.callSync requires opId");
  }
  int32_t op_id = 0;
  if (LEPUS_ToInt32(ctx, &op_id, argv[0]) != 0) {
    return LEPUS_EXCEPTION;
  }

  volta_host_vtable_t vt{};
  if (!VoltaRegistry::Instance().CopyVTable(&vt) || vt.call_sync == nullptr) {
    return LEPUS_NULL;
  }

  auto state = FindMtsState(ctx);
  int32_t instance_id = -1;
  if (state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    instance_id = state->instance_id;
  }

  const size_t arg_count = static_cast<size_t>(argc - 1);
  volta_val_t inline_args[kInlineArgCount];
  std::vector<volta_val_t> heap_args;
  volta_val_t* arg_ptr = inline_args;
  if (arg_count > kInlineArgCount) {
    heap_args.resize(arg_count);
    arg_ptr = heap_args.data();
  }

  const bool is_gc = LEPUS_IsGCMode(ctx) != 0;
  HandleScope arg_scope(ctx);
  std::vector<const char*> cstrings_kept;
  cstrings_kept.reserve(arg_count);
  std::vector<LEPUSValue> buffers_kept;
  buffers_kept.reserve(arg_count);
  auto cleanup_borrowed = [&]() {
    if (!is_gc) {
      for (const char* s : cstrings_kept) {
        LEPUS_FreeCString(ctx, s);
      }
      for (LEPUSValue ab : buffers_kept) {
        LEPUS_FreeValue(ctx, ab);
      }
    }
  };

  for (size_t i = 0; i < arg_count; ++i) {
    LEPUSValueConst v = argv[i + 1];
    volta_val_t& dst = arg_ptr[i];
    dst = volta_val_t{};
    if (LEPUS_IsNull(v) || LEPUS_IsUndefined(v)) {
      dst.tag = VOLTA_VAL_NULL;
    } else if (LEPUS_IsBool(v)) {
      dst.tag = VOLTA_VAL_BOOL;
      dst.u.i32 = LEPUS_ToBool(ctx, v) ? 1 : 0;
    } else if (LEPUS_IsNumber(v)) {
      if (LEPUS_VALUE_GET_TAG(v) == LEPUS_TAG_INT) {
        dst.tag = VOLTA_VAL_I32;
        dst.u.i32 = LEPUS_VALUE_GET_INT(v);
      } else {
        double d = 0.0;
        LEPUS_ToFloat64(ctx, &d, v);
        int32_t i32 = 0;
        if (IsExactInt32(d, &i32)) {
          dst.tag = VOLTA_VAL_I32;
          dst.u.i32 = i32;
        } else {
          dst.tag = VOLTA_VAL_F64;
          dst.u.f64 = d;
        }
      }
    } else if (LEPUS_IsString(v)) {
      size_t slen = 0;
      const char* s = LEPUS_ToCStringLen(ctx, &slen, v);
      if (s == nullptr) {
        cleanup_borrowed();
        return LEPUS_EXCEPTION;
      }
      cstrings_kept.push_back(s);
      if (is_gc) {
        arg_scope.PushHandle(reinterpret_cast<void*>(&cstrings_kept.back()),
                             HANDLE_TYPE_CSTRING);
      }
      dst.tag = VOLTA_VAL_UTF8;
      dst.len = static_cast<uint32_t>(slen);
      dst.u.ptr = reinterpret_cast<const uint8_t*>(s);
    } else if (LEPUS_IsTypedArray(ctx, v)) {
      size_t byte_offset = 0;
      size_t byte_length = 0;
      size_t bpe = 0;
      LEPUSValue ab = LEPUS_GetTypedArrayBuffer(ctx, v, &byte_offset,
                                                &byte_length, &bpe);
      if (LEPUS_IsException(ab)) {
        cleanup_borrowed();
        return LEPUS_EXCEPTION;
      }
      buffers_kept.push_back(ab);
      if (is_gc) {
        arg_scope.PushHandle(&buffers_kept.back(), HANDLE_TYPE_LEPUS_VALUE);
      }
      size_t ab_size = 0;
      uint8_t* data = LEPUS_GetArrayBuffer(ctx, &ab_size, ab);
      if (data == nullptr || byte_offset > ab_size ||
          byte_length > ab_size - byte_offset) {
        cleanup_borrowed();
        return LEPUS_ThrowTypeError(ctx, "Invalid TypedArray buffer");
      }
      dst.tag = VOLTA_VAL_BYTES;
      dst.len = static_cast<uint32_t>(byte_length);
      dst.u.ptr = data + byte_offset;
    } else if (LEPUS_IsArrayBuffer(v)) {
      size_t ab_size = 0;
      uint8_t* data = LEPUS_GetArrayBuffer(ctx, &ab_size, v);
      dst.tag = VOLTA_VAL_BYTES;
      dst.len = static_cast<uint32_t>(ab_size);
      dst.u.ptr = data;
    } else {
      cleanup_borrowed();
      return LEPUS_ThrowTypeError(
          ctx, "__volta.callSync unsupported argument type");
    }
  }

  volta_val_t out_ret{};
  out_ret.tag = VOLTA_VAL_NULL;
  volta_release_val_fn release_fn = nullptr;
  int32_t rc = vt.call_sync(instance_id, op_id, arg_ptr,
                            static_cast<uint32_t>(arg_count), &out_ret,
                            &release_fn);
  cleanup_borrowed();

  LEPUSValue js_ret = LEPUS_NULL;
  if (rc != 0) {
    std::string msg =
        (out_ret.tag == VOLTA_VAL_UTF8 && out_ret.u.ptr != nullptr)
            ? std::string(reinterpret_cast<const char*>(out_ret.u.ptr),
                          out_ret.len)
            : ("Volta callSync failed (" + std::to_string(rc) + ")");
    if (release_fn != nullptr) {
      release_fn(&out_ret);
    }
    return ThrowMtsErrorWithCode(ctx, msg, rc);
  }

  js_ret = VoltaValToLepus(ctx, out_ret);
  if (release_fn != nullptr) {
    release_fn(&out_ret);
  }
  return js_ret;
}

LEPUSValue MtsVoltaUnsubscribe(LEPUSContext* ctx, LEPUSValueConst /*this_val*/,
                               int /*argc*/, LEPUSValueConst* /*argv*/,
                               int /*magic*/, LEPUSValue* func_data) {
  int32_t evt_code = 0;
  int64_t listener_id = 0;
  LEPUS_ToInt32(ctx, &evt_code, func_data[0]);
  LEPUS_ToInt64(ctx, &listener_id, func_data[1]);

  auto state = FindMtsState(ctx);
  if (!state || !state->alive.load(std::memory_order_acquire)) {
    return LEPUS_UNDEFINED;
  }

  std::shared_ptr<MtsListenerEntry> removed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->stream_listeners.find(evt_code);
    if (it != state->stream_listeners.end()) {
      auto& vec = it->second;
      for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
        if ((*vit)->id == static_cast<uint64_t>(listener_id)) {
          (*vit)->active = false;
          removed = std::move(*vit);
          vec.erase(vit);
          break;
        }
      }
      if (vec.empty()) {
        state->stream_listeners.erase(it);
      }
    }
  }
  // `removed` (if non-null) is released when it leaves scope (or after an
  // active dispatch snapshot finishes holding its shared_ptr on this thread).
  return LEPUS_UNDEFINED;
}

LEPUSValue MtsVoltaOnStream(LEPUSContext* ctx, LEPUSValueConst /*this_val*/,
                            int argc, LEPUSValueConst* argv) {
  if (argc < 2 || !LEPUS_IsFunction(ctx, argv[1])) {
    return LEPUS_ThrowTypeError(
        ctx, "__volta.onStream requires (evtCode, listener)");
  }
  int32_t evt_code = 0;
  if (LEPUS_ToInt32(ctx, &evt_code, argv[0]) != 0) {
    return LEPUS_EXCEPTION;
  }
  auto state = FindMtsState(ctx);
  if (!state) {
    return LEPUS_ThrowTypeError(ctx, "__volta MTS context not registered");
  }

  uint64_t listener_id = VoltaRegistry::Instance().next_listener_id.fetch_add(
      1, std::memory_order_relaxed);
  auto entry = std::make_shared<MtsListenerEntry>(listener_id, ctx, argv[1]);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->stream_listeners[evt_code].push_back(std::move(entry));
  }

  LEPUSValue data[2] = {
      LEPUS_NewInt32(ctx, evt_code),
      LEPUS_NewInt64(ctx, static_cast<int64_t>(listener_id)),
  };
  LEPUSValue unsub =
      LEPUS_NewCFunctionData(ctx, &MtsVoltaUnsubscribe, 0, 0, 2, data);
  if (!LEPUS_IsGCMode(ctx)) {
    LEPUS_FreeValue(ctx, data[0]);
    LEPUS_FreeValue(ctx, data[1]);
  }
  return unsub;
}

LEPUSValue MtsCryptoGetRandomValues(LEPUSContext* ctx,
                                    LEPUSValueConst /*this_val*/, int argc,
                                    LEPUSValueConst* argv) {
  if (argc < 1 || !LEPUS_IsTypedArray(ctx, argv[0])) {
    return LEPUS_ThrowTypeError(
        ctx, "crypto.getRandomValues requires an integer TypedArray");
  }
  LEPUSTypedArrayType ta_type = LEPUS_GetTypedArrayType(ctx, argv[0]);
  if (ta_type == LEPUS_TYPED_UNKNOW || ta_type == LEPUS_TYPED_FLOAT32_ARRAY ||
      ta_type == LEPUS_TYPED_FLOAT64_ARRAY) {
    return LEPUS_ThrowTypeError(
        ctx, "crypto.getRandomValues does not support Float TypedArrays");
  }
  size_t byte_offset = 0;
  size_t byte_length = 0;
  size_t bpe = 0;
  LEPUSValue ab = LEPUS_GetTypedArrayBuffer(ctx, argv[0], &byte_offset,
                                            &byte_length, &bpe);
  if (LEPUS_IsException(ab)) {
    return LEPUS_EXCEPTION;
  }
  const bool is_gc = LEPUS_IsGCMode(ctx) != 0;
  if (byte_length > kMaxCryptoRandomBytes) {
    if (!is_gc) {
      LEPUS_FreeValue(ctx, ab);
    }
    return LEPUS_ThrowRangeError(
        ctx, "QuotaExceededError: byteLength exceeds 65536");
  }
  size_t ab_size = 0;
  uint8_t* data = LEPUS_GetArrayBuffer(ctx, &ab_size, ab);
  if (data == nullptr || byte_offset > ab_size ||
      byte_length > ab_size - byte_offset) {
    if (!is_gc) {
      LEPUS_FreeValue(ctx, ab);
    }
    return LEPUS_ThrowTypeError(ctx, "Invalid TypedArray backing buffer");
  }
  if (!FillRandomBytes(data + byte_offset, byte_length)) {
    if (!is_gc) {
      LEPUS_FreeValue(ctx, ab);
    }
    return LEPUS_ThrowInternalError(ctx, "CSPRNG failed");
  }
  if (!is_gc) {
    LEPUS_FreeValue(ctx, ab);
    return LEPUS_DupValue(ctx, argv[0]);
  }
  return argv[0];
}

LEPUSValue MtsCryptoRandomUUID(LEPUSContext* ctx, LEPUSValueConst /*this_val*/,
                               int /*argc*/, LEPUSValueConst* /*argv*/) {
  std::string uuid = GenerateRandomUUID();
  return LEPUS_NewStringLen(ctx, uuid.data(), uuid.size());
}

void InstallMtsCrypto(LEPUSContext* ctx, LEPUSValue global) {
  const bool is_gc = LEPUS_IsGCMode(ctx) != 0;
  LEPUSValue crypto_obj = LEPUS_GetPropertyStr(ctx, global, "crypto");
  HandleScope scope(ctx, &crypto_obj, HANDLE_TYPE_LEPUS_VALUE);
  bool created = false;
  if (!LEPUS_IsObject(crypto_obj)) {
    if (!is_gc) {
      LEPUS_FreeValue(ctx, crypto_obj);
    }
    crypto_obj = LEPUS_NewObject(ctx);
    created = true;
  }

  LEPUSValue existing_grv =
      LEPUS_GetPropertyStr(ctx, crypto_obj, "getRandomValues");
  if (!LEPUS_IsFunction(ctx, existing_grv)) {
    LEPUS_SetPropertyStr(
        ctx, crypto_obj, "getRandomValues",
        LEPUS_NewCFunction(ctx, &MtsCryptoGetRandomValues, "getRandomValues",
                           1));
  }
  if (!is_gc) {
    LEPUS_FreeValue(ctx, existing_grv);
  }

  LEPUSValue existing_uuid =
      LEPUS_GetPropertyStr(ctx, crypto_obj, "randomUUID");
  if (!LEPUS_IsFunction(ctx, existing_uuid)) {
    LEPUS_SetPropertyStr(
        ctx, crypto_obj, "randomUUID",
        LEPUS_NewCFunction(ctx, &MtsCryptoRandomUUID, "randomUUID", 0));
  }
  if (!is_gc) {
    LEPUS_FreeValue(ctx, existing_uuid);
  }

  if (created) {
    LEPUS_SetPropertyStr(ctx, global, "crypto", crypto_obj);
  } else if (!is_gc) {
    LEPUS_FreeValue(ctx, crypto_obj);
  }
}

void DispatchMtsStreamOnEngineThread(
    std::weak_ptr<MtsSparkState> weak_state, int32_t evt_code,
    std::shared_ptr<std::vector<OwnedVoltaVal>> payload) {
  auto state = weak_state.lock();
  if (!state || !state->alive.load(std::memory_order_acquire) ||
      state->ctx == nullptr) {
    return;
  }

  std::vector<std::shared_ptr<MtsListenerEntry>> snapshot;
  std::function<void()> flush_cb;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->stream_listeners.find(evt_code);
    if (it == state->stream_listeners.end() || it->second.empty()) {
      return;
    }
    snapshot = it->second;
    flush_cb = state->flush_cb;
  }

  LEPUSContext* ctx = state->ctx;
  const bool is_gc = LEPUS_IsGCMode(ctx) != 0;

  std::deque<std::vector<volta_val_t>> view_arena;
  const size_t arg_count = payload ? payload->size() : 0;
  std::vector<LEPUSValue> js_args(arg_count, LEPUS_UNDEFINED);
  HandleScope scope(ctx);
  for (size_t i = 0; i < arg_count; ++i) {
    scope.PushHandle(&js_args[i], HANDLE_TYPE_LEPUS_VALUE);
  }
  for (size_t i = 0; i < arg_count; ++i) {
    volta_val_t view = BuildView((*payload)[i], view_arena);
    js_args[i] = VoltaValToLepus(ctx, view);
  }

  bool any_invoked = false;
  for (const auto& entry : snapshot) {
    if (!state->alive.load(std::memory_order_acquire)) {
      break;
    }
    if (!entry || !entry->active) {
      continue;
    }
    LEPUSValue fn = entry->Get();
    if (!LEPUS_IsFunction(ctx, fn)) {
      continue;
    }
    any_invoked = true;
    LEPUSValue ret =
        LEPUS_Call(ctx, fn, LEPUS_UNDEFINED, static_cast<int>(js_args.size()),
                   js_args.empty() ? nullptr : js_args.data());
    if (LEPUS_IsException(ret)) {
      LEPUSValue exc = LEPUS_GetException(ctx);
      if (!is_gc) {
        LEPUS_FreeValue(ctx, exc);
      }
    } else if (!is_gc) {
      LEPUS_FreeValue(ctx, ret);
    }
  }

  if (!is_gc) {
    for (LEPUSValue arg : js_args) {
      LEPUS_FreeValue(ctx, arg);
    }
  }

  // Drain any microtasks scheduled by MTS stream listeners.
  LEPUSContext* pending_ctx = nullptr;
  while (LEPUS_ExecutePendingJob(LEPUS_GetRuntime(ctx), &pending_ctx) > 0) {
  }

  // Coalesce a single element-tree flush when at least one MTS listener ran.
  if (any_invoked && state->alive.load(std::memory_order_acquire)) {
    if (flush_cb) {
      flush_cb();
    } else {
      LEPUSValue global = LEPUS_GetGlobalObject(ctx);
      HandleScope flush_scope(ctx, &global, HANDLE_TYPE_LEPUS_VALUE);
      LEPUSValue flush_fn =
          LEPUS_GetPropertyStr(ctx, global, "__FlushElementTree");
      flush_scope.PushHandle(&flush_fn, HANDLE_TYPE_LEPUS_VALUE);
      if (LEPUS_IsFunction(ctx, flush_fn)) {
        LEPUSValue flush_ret =
            LEPUS_Call(ctx, flush_fn, LEPUS_UNDEFINED, 0, nullptr);
        if (LEPUS_IsException(flush_ret)) {
          LEPUSValue exc = LEPUS_GetException(ctx);
          if (!is_gc) {
            LEPUS_FreeValue(ctx, exc);
          }
        } else if (!is_gc) {
          LEPUS_FreeValue(ctx, flush_ret);
        }
      }
      if (!is_gc) {
        LEPUS_FreeValue(ctx, flush_fn);
        LEPUS_FreeValue(ctx, global);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// BTS (JSI — PrimJS / JSC / V8) bindings
// ---------------------------------------------------------------------------

runtime::js::Value CreateJsiErrorWithCode(runtime::js::Runtime& rt,
                                          const std::string& msg,
                                          int32_t code) {
  auto err_ctor = rt.global().getPropertyAsFunction(rt, "Error");
  if (err_ctor) {
    auto err_val = err_ctor->callAsConstructor(
        rt, runtime::js::String::createFromUtf8(rt, msg));
    if (err_val && err_val->isObject()) {
      err_val->getObject(rt).setProperty(rt, "code",
                                         static_cast<double>(code));
      return std::move(*err_val);
    }
  }
  runtime::js::Object fallback(rt);
  fallback.setProperty(rt, "message",
                       runtime::js::String::createFromUtf8(rt, msg));
  fallback.setProperty(rt, "code", static_cast<double>(code));
  return runtime::js::Value(std::move(fallback));
}

runtime::js::Value VoltaValToJsi(runtime::js::Runtime& rt,
                                 const volta_val_t& val, int depth = 0) {
  switch (val.tag) {
    case VOLTA_VAL_NULL:
      return runtime::js::Value::null();
    case VOLTA_VAL_BOOL:
      return runtime::js::Value(val.u.i32 != 0);
    case VOLTA_VAL_I32:
      return runtime::js::Value(static_cast<int>(val.u.i32));
    case VOLTA_VAL_F64:
      return runtime::js::Value(val.u.f64);
    case VOLTA_VAL_UTF8: {
      const uint8_t empty = 0;
      const uint8_t* ptr =
          (val.u.ptr != nullptr && val.len > 0) ? val.u.ptr : &empty;
      return runtime::js::Value(
          runtime::js::String::createFromUtf8(rt, ptr, val.len));
    }
    case VOLTA_VAL_BYTES: {
      const uint8_t empty = 0;
      const uint8_t* ptr =
          (val.u.ptr != nullptr && val.len > 0) ? val.u.ptr : &empty;
      runtime::js::ArrayBuffer ab(rt, ptr, val.len);
      auto ctor = rt.global().getPropertyAsFunction(rt, "Uint8Array");
      if (ctor) {
        auto u8 = ctor->callAsConstructor(rt, runtime::js::Value(std::move(ab)));
        if (u8) {
          return std::move(*u8);
        }
      }
      return runtime::js::Value(runtime::js::ArrayBuffer(rt, ptr, val.len));
    }
    case VOLTA_VAL_TUPLE: {
      if (depth >= kMaxValDepth) {
        return runtime::js::Value::null();
      }
      auto arr_opt = runtime::js::Array::createWithLength(rt, val.len);
      if (!arr_opt) {
        return runtime::js::Value::null();
      }
      for (uint32_t i = 0; i < val.len; ++i) {
        arr_opt->setValueAtIndex(
            rt, i, VoltaValToJsi(rt, val.u.items[i], depth + 1));
      }
      return runtime::js::Value(std::move(*arr_opt));
    }
    default:
      return runtime::js::Value::null();
  }
}

bool ExtractJsiArrayBufferView(runtime::js::Runtime& rt,
                               const runtime::js::Object& obj,
                               uint8_t** out_data, size_t* out_len,
                               bool require_integer_typed_array) {
  if (!require_integer_typed_array && obj.isArrayBuffer(rt)) {
    runtime::js::ArrayBuffer ab = obj.getArrayBuffer(rt);
    *out_data = ab.data(rt);
    *out_len = ab.size(rt);
    return true;
  }
  auto buf_prop = obj.getProperty(rt, "buffer");
  if (!buf_prop || !buf_prop->isObject()) {
    return false;
  }
  runtime::js::Object buf_obj = buf_prop->getObject(rt);
  if (!buf_obj.isArrayBuffer(rt)) {
    return false;
  }
  auto offset_prop = obj.getProperty(rt, "byteOffset");
  auto length_prop = obj.getProperty(rt, "byteLength");
  if (!offset_prop || !offset_prop->isNumber() || !length_prop ||
      !length_prop->isNumber()) {
    return false;
  }
  if (require_integer_typed_array) {
    // Reject DataView and Float32Array/Float64Array per WebCrypto spec.
    auto bpe_prop = obj.getProperty(rt, "BYTES_PER_ELEMENT");
    if (!bpe_prop || !bpe_prop->isNumber()) {
      return false;
    }
    auto ctor_prop = obj.getProperty(rt, "constructor");
    if (ctor_prop && ctor_prop->isObject()) {
      auto name_prop = ctor_prop->getObject(rt).getProperty(rt, "name");
      if (name_prop && name_prop->isString()) {
        std::string ctor_name = name_prop->getString(rt).utf8(rt);
        if (ctor_name == "Float32Array" || ctor_name == "Float64Array" ||
            ctor_name == "DataView") {
          return false;
        }
      }
    }
  }
  double offset_d = offset_prop->getNumber();
  double length_d = length_prop->getNumber();
  if (offset_d < 0.0 || length_d < 0.0) {
    return false;
  }
  size_t byte_offset = static_cast<size_t>(offset_d);
  size_t byte_length = static_cast<size_t>(length_d);
  runtime::js::ArrayBuffer ab = buf_obj.getArrayBuffer(rt);
  size_t ab_size = ab.size(rt);
  if (byte_offset > ab_size || byte_length > ab_size - byte_offset) {
    return false;
  }
  uint8_t* data = ab.data(rt);
  if (data == nullptr && byte_length > 0) {
    return false;
  }
  *out_data = data ? (data + byte_offset) : nullptr;
  *out_len = byte_length;
  return true;
}

bool ConvertJsiArgs(runtime::js::Runtime& rt, const runtime::js::Value* args,
                    size_t arg_count, volta_val_t* out_args,
                    std::vector<std::string>& kept_strings,
                    std::string* out_err) {
  kept_strings.reserve(arg_count);
  for (size_t i = 0; i < arg_count; ++i) {
    const runtime::js::Value& v = args[i];
    volta_val_t& dst = out_args[i];
    dst = volta_val_t{};
    if (v.isNull() || v.isUndefined()) {
      dst.tag = VOLTA_VAL_NULL;
    } else if (v.isBool()) {
      dst.tag = VOLTA_VAL_BOOL;
      dst.u.i32 = v.getBool() ? 1 : 0;
    } else if (v.isNumber()) {
      double d = v.getNumber();
      int32_t i32 = 0;
      if (IsExactInt32(d, &i32)) {
        dst.tag = VOLTA_VAL_I32;
        dst.u.i32 = i32;
      } else {
        dst.tag = VOLTA_VAL_F64;
        dst.u.f64 = d;
      }
    } else if (v.isString()) {
      kept_strings.push_back(v.getString(rt).utf8(rt));
      const std::string& s = kept_strings.back();
      dst.tag = VOLTA_VAL_UTF8;
      dst.len = static_cast<uint32_t>(s.size());
      dst.u.ptr = reinterpret_cast<const uint8_t*>(s.data());
    } else if (v.isObject()) {
      uint8_t* data = nullptr;
      size_t len = 0;
      if (ExtractJsiArrayBufferView(rt, v.getObject(rt), &data, &len, false)) {
        dst.tag = VOLTA_VAL_BYTES;
        dst.len = static_cast<uint32_t>(len);
        dst.u.ptr = data;
      } else {
        *out_err = "__volta unsupported object argument";
        return false;
      }
    } else {
      *out_err = "__volta unsupported argument type";
      return false;
    }
  }
  return true;
}

class VoltaBtsHostObject : public runtime::js::HostObject {
 public:
  explicit VoltaBtsHostObject(std::weak_ptr<BtsSparkState> state)
      : state_(std::move(state)) {}

  runtime::js::Value get(runtime::js::Runtime* rt,
                         const runtime::js::PropNameID& name) override {
    std::string prop = name.utf8(*rt);
    auto weak_state = state_;

    if (prop == "op") {
      return runtime::js::Function::createFromHostFunction(
          *rt, runtime::js::PropNameID::forAscii(*rt, "op"), 5,
          [weak_state](runtime::js::Runtime& runtime,
                       const runtime::js::Value& /*thisVal*/,
                       const runtime::js::Value* args, size_t count)
              -> base::expected<runtime::js::Value,
                                runtime::js::JSINativeException> {
            if (count < 1) {
              return runtime::js::Value(0);
            }
            volta_host_vtable_t vt{};
            if (!VoltaRegistry::Instance().CopyVTable(&vt) ||
                vt.op == nullptr) {
              return runtime::js::Value(0);
            }
            auto st = weak_state.lock();
            int32_t instance_id = st ? st->instance_id : -1;
            int32_t vals[5] = {0, 0, 0, 0, 0};
            size_t n = count < 5 ? count : 5;
            for (size_t i = 0; i < n; ++i) {
              if (args[i].isNumber()) {
                vals[i] = static_cast<int32_t>(args[i].getNumber());
              } else if (args[i].isBool()) {
                vals[i] = args[i].getBool() ? 1 : 0;
              }
            }
            int32_t rc = vt.op(instance_id, vals[0], vals[1], vals[2], vals[3],
                               vals[4]);
            return runtime::js::Value(static_cast<int>(rc));
          });
    }

    if (prop == "callSync") {
      return runtime::js::Function::createFromHostFunction(
          *rt, runtime::js::PropNameID::forAscii(*rt, "callSync"), 1,
          [weak_state](runtime::js::Runtime& runtime,
                       const runtime::js::Value& /*thisVal*/,
                       const runtime::js::Value* args, size_t count)
              -> base::expected<runtime::js::Value,
                                runtime::js::JSINativeException> {
            if (count < 1 || !args[0].isNumber()) {
              return base::unexpected(
                  BUILD_JSI_NATIVE_EXCEPTION("__volta.callSync requires opId"));
            }
            volta_host_vtable_t vt{};
            if (!VoltaRegistry::Instance().CopyVTable(&vt) ||
                vt.call_sync == nullptr) {
              return runtime::js::Value::null();
            }
            auto st = weak_state.lock();
            int32_t instance_id = st ? st->instance_id : -1;
            int32_t op_id = static_cast<int32_t>(args[0].getNumber());

            const size_t arg_count = count - 1;
            volta_val_t inline_args[kInlineArgCount];
            std::vector<volta_val_t> heap_args;
            volta_val_t* arg_ptr = inline_args;
            if (arg_count > kInlineArgCount) {
              heap_args.resize(arg_count);
              arg_ptr = heap_args.data();
            }
            std::vector<std::string> kept_strings;
            std::string conv_err;
            if (!ConvertJsiArgs(runtime, args + 1, arg_count, arg_ptr,
                                kept_strings, &conv_err)) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(conv_err));
            }

            volta_val_t out_ret{};
            out_ret.tag = VOLTA_VAL_NULL;
            volta_release_val_fn release_fn = nullptr;
            int32_t rc = vt.call_sync(instance_id, op_id, arg_ptr,
                                      static_cast<uint32_t>(arg_count),
                                      &out_ret, &release_fn);
            if (rc != 0) {
              std::string msg =
                  (out_ret.tag == VOLTA_VAL_UTF8 && out_ret.u.ptr != nullptr)
                      ? std::string(
                            reinterpret_cast<const char*>(out_ret.u.ptr),
                            out_ret.len)
                      : ("Volta callSync failed (" + std::to_string(rc) + ")");
              if (release_fn != nullptr) {
                release_fn(&out_ret);
              }
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(msg));
            }

            runtime::js::Value js_ret = VoltaValToJsi(runtime, out_ret);
            if (release_fn != nullptr) {
              release_fn(&out_ret);
            }
            return js_ret;
          });
    }

    if (prop == "callAsync") {
      return runtime::js::Function::createFromHostFunction(
          *rt, runtime::js::PropNameID::forAscii(*rt, "callAsync"), 1,
          [weak_state](runtime::js::Runtime& runtime,
                       const runtime::js::Value& /*thisVal*/,
                       const runtime::js::Value* args, size_t count)
              -> base::expected<runtime::js::Value,
                                runtime::js::JSINativeException> {
            if (count < 1 || !args[0].isNumber()) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "__volta.callAsync requires opId"));
            }
            auto st = weak_state.lock();
            if (!st || !st->alive.load(std::memory_order_acquire)) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "__volta BTS runtime has been destroyed"));
            }

            auto promise_ctor =
                runtime.global().getPropertyAsFunction(runtime, "Promise");
            if (!promise_ctor) {
              return base::unexpected(
                  BUILD_JSI_NATIVE_EXCEPTION("Promise constructor not found"));
            }

            const size_t arg_count = count - 1;
            volta_val_t inline_args[kInlineArgCount];
            std::vector<volta_val_t> heap_args;
            volta_val_t* arg_ptr = inline_args;
            if (arg_count > kInlineArgCount) {
              heap_args.resize(arg_count);
              arg_ptr = heap_args.data();
            }
            std::vector<std::string> kept_strings;
            std::string conv_err;
            if (!ConvertJsiArgs(runtime, args + 1, arg_count, arg_ptr,
                                kept_strings, &conv_err)) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(conv_err));
            }

            std::shared_ptr<runtime::js::Function> resolve_fn;
            std::shared_ptr<runtime::js::Function> reject_fn;
            runtime::js::Function executor =
                runtime::js::Function::createFromHostFunction(
                    runtime,
                    runtime::js::PropNameID::forAscii(runtime, "executor"), 2,
                    [&resolve_fn, &reject_fn](
                        runtime::js::Runtime& inner_rt,
                        const runtime::js::Value& /*thisVal*/,
                        const runtime::js::Value* exec_args, size_t exec_argc)
                        -> base::expected<runtime::js::Value,
                                          runtime::js::JSINativeException> {
                      if (exec_argc >= 2 && exec_args[0].isObject() &&
                          exec_args[1].isObject()) {
                        auto r0 = exec_args[0].getObject(inner_rt);
                        auto r1 = exec_args[1].getObject(inner_rt);
                        if (r0.isFunction(inner_rt) &&
                            r1.isFunction(inner_rt)) {
                          resolve_fn = std::make_shared<runtime::js::Function>(
                              r0.getFunction(inner_rt));
                          reject_fn = std::make_shared<runtime::js::Function>(
                              r1.getFunction(inner_rt));
                        }
                      }
                      return runtime::js::Value::undefined();
                    });

            auto promise_val = promise_ctor->callAsConstructor(
                runtime, runtime::js::Value(std::move(executor)));
            if (!promise_val) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "Failed to construct Promise in __volta.callAsync"));
            }
            if (!resolve_fn || !reject_fn) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "Promise executor failed to capture resolve/reject"));
            }

            volta_host_vtable_t vt{};
            if (!VoltaRegistry::Instance().CopyVTable(&vt) ||
                vt.call_async == nullptr) {
              runtime::js::Value err = CreateJsiErrorWithCode(
                  runtime, "Volta host vtable not registered", -1);
              reject_fn->call(runtime, err);
              return std::move(*promise_val);
            }

            uintptr_t handle =
                VoltaRegistry::Instance().next_promise_handle.fetch_add(
                    1, std::memory_order_relaxed);
            if (handle == 0) {
              handle = VoltaRegistry::Instance().next_promise_handle.fetch_add(
                  1, std::memory_order_relaxed);
            }
            {
              std::lock_guard<std::mutex> lock(st->mutex);
              st->pending_promises.emplace(
                  handle,
                  BtsPendingPromise{std::move(resolve_fn),
                                    std::move(reject_fn)});
            }
            {
              auto& reg = VoltaRegistry::Instance();
              std::lock_guard<std::mutex> lock(reg.contexts_mutex);
              reg.pending_promises.emplace(handle, st);
            }

            int32_t op_id = static_cast<int32_t>(args[0].getNumber());
            vt.call_async(st->instance_id, op_id, arg_ptr,
                          static_cast<uint32_t>(arg_count),
                          reinterpret_cast<void*>(handle),
                          &volta_complete_async);

            return std::move(*promise_val);
          });
    }

    if (prop == "onStream") {
      return runtime::js::Function::createFromHostFunction(
          *rt, runtime::js::PropNameID::forAscii(*rt, "onStream"), 2,
          [weak_state](runtime::js::Runtime& runtime,
                       const runtime::js::Value& /*thisVal*/,
                       const runtime::js::Value* args, size_t count)
              -> base::expected<runtime::js::Value,
                                runtime::js::JSINativeException> {
            if (count < 2 || !args[0].isNumber() || !args[1].isObject() ||
                !args[1].getObject(runtime).isFunction(runtime)) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "__volta.onStream requires (evtCode, listener)"));
            }
            auto st = weak_state.lock();
            if (!st || !st->alive.load(std::memory_order_acquire)) {
              return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                  "__volta BTS runtime has been destroyed"));
            }
            int32_t evt_code = static_cast<int32_t>(args[0].getNumber());
            uint64_t listener_id =
                VoltaRegistry::Instance().next_listener_id.fetch_add(
                    1, std::memory_order_relaxed);
            auto fn = std::make_shared<runtime::js::Function>(
                args[1].getObject(runtime).getFunction(runtime));
            {
              std::lock_guard<std::mutex> lock(st->mutex);
              st->stream_listeners[evt_code].push_back(
                  BtsListenerEntry{listener_id, std::move(fn)});
            }

            return runtime::js::Function::createFromHostFunction(
                runtime,
                runtime::js::PropNameID::forAscii(runtime, "unsubscribe"), 0,
                [weak_state, evt_code, listener_id](
                    runtime::js::Runtime& /*inner_rt*/,
                    const runtime::js::Value& /*thisVal*/,
                    const runtime::js::Value* /*uargs*/, size_t /*ucount*/)
                    -> base::expected<runtime::js::Value,
                                      runtime::js::JSINativeException> {
                  auto locked = weak_state.lock();
                  if (!locked ||
                      !locked->alive.load(std::memory_order_acquire)) {
                    return runtime::js::Value::undefined();
                  }
                  std::lock_guard<std::mutex> lock(locked->mutex);
                  auto it = locked->stream_listeners.find(evt_code);
                  if (it != locked->stream_listeners.end()) {
                    auto& vec = it->second;
                    for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
                      if (vit->id == listener_id) {
                        vec.erase(vit);
                        break;
                      }
                    }
                    if (vec.empty()) {
                      locked->stream_listeners.erase(it);
                    }
                  }
                  return runtime::js::Value::undefined();
                });
          });
    }

    return runtime::js::Value::undefined();
  }

  std::vector<runtime::js::PropNameID> getPropertyNames(
      runtime::js::Runtime& rt) override {
    std::vector<runtime::js::PropNameID> props;
    props.push_back(runtime::js::PropNameID::forAscii(rt, "op"));
    props.push_back(runtime::js::PropNameID::forAscii(rt, "callSync"));
    props.push_back(runtime::js::PropNameID::forAscii(rt, "callAsync"));
    props.push_back(runtime::js::PropNameID::forAscii(rt, "onStream"));
    return props;
  }

 private:
  std::weak_ptr<BtsSparkState> state_;
};

void InstallBtsCrypto(runtime::js::Runtime& rt, runtime::js::Object& global) {
  auto existing = global.getProperty(rt, "crypto");
  runtime::js::Object crypto_obj = (existing && existing->isObject())
                                       ? existing->getObject(rt)
                                       : runtime::js::Object(rt);
  bool created = !(existing && existing->isObject());

  auto existing_grv = crypto_obj.getProperty(rt, "getRandomValues");
  if (!existing_grv || !existing_grv->isObject() ||
      !existing_grv->getObject(rt).isFunction(rt)) {
    crypto_obj.setProperty(
        rt, "getRandomValues",
        runtime::js::Function::createFromHostFunction(
            rt, runtime::js::PropNameID::forAscii(rt, "getRandomValues"), 1,
            [](runtime::js::Runtime& runtime,
               const runtime::js::Value& /*thisVal*/,
               const runtime::js::Value* args, size_t count)
                -> base::expected<runtime::js::Value,
                                  runtime::js::JSINativeException> {
              if (count < 1 || !args[0].isObject()) {
                return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                    "crypto.getRandomValues requires an integer TypedArray"));
              }
              uint8_t* data = nullptr;
              size_t len = 0;
              if (!ExtractJsiArrayBufferView(runtime, args[0].getObject(runtime),
                                             &data, &len, true)) {
                return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                    "crypto.getRandomValues requires an integer TypedArray"));
              }
              if (len > kMaxCryptoRandomBytes) {
                return base::unexpected(BUILD_JSI_NATIVE_EXCEPTION(
                    "QuotaExceededError: byteLength exceeds 65536"));
              }
              if (!FillRandomBytes(data, len)) {
                return base::unexpected(
                    BUILD_JSI_NATIVE_EXCEPTION("CSPRNG failed"));
              }
              return runtime::js::Value(runtime, args[0]);
            }));
  }

  auto existing_uuid = crypto_obj.getProperty(rt, "randomUUID");
  if (!existing_uuid || !existing_uuid->isObject() ||
      !existing_uuid->getObject(rt).isFunction(rt)) {
    crypto_obj.setProperty(
        rt, "randomUUID",
        runtime::js::Function::createFromHostFunction(
            rt, runtime::js::PropNameID::forAscii(rt, "randomUUID"), 0,
            [](runtime::js::Runtime& runtime,
               const runtime::js::Value& /*thisVal*/,
               const runtime::js::Value* /*args*/, size_t /*count*/)
                -> base::expected<runtime::js::Value,
                                  runtime::js::JSINativeException> {
              return runtime::js::String::createFromUtf8(runtime,
                                                         GenerateRandomUUID());
            }));
  }

  if (created) {
    global.setProperty(rt, "crypto", std::move(crypto_obj));
  }
}

void DispatchBtsStreamOnJsThread(
    std::weak_ptr<BtsSparkState> weak_state, int32_t evt_code,
    std::shared_ptr<std::vector<OwnedVoltaVal>> payload) {
  auto state = weak_state.lock();
  if (!state || !state->alive.load(std::memory_order_acquire) ||
      state->runtime == nullptr) {
    return;
  }

  std::vector<BtsListenerEntry> snapshot;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->stream_listeners.find(evt_code);
    if (it == state->stream_listeners.end() || it->second.empty()) {
      return;
    }
    snapshot = it->second;
  }

  runtime::js::Runtime& rt = *state->runtime;
  runtime::js::Scope scope(rt);
  std::deque<std::vector<volta_val_t>> view_arena;
  std::vector<runtime::js::Value> js_args;
  if (payload) {
    js_args.reserve(payload->size());
    for (const auto& item : *payload) {
      volta_val_t view = BuildView(item, view_arena);
      js_args.push_back(VoltaValToJsi(rt, view));
    }
  }

  const runtime::js::Value* args_ptr =
      js_args.empty() ? nullptr : js_args.data();
  for (const auto& entry : snapshot) {
    if (!state->alive.load(std::memory_order_acquire)) {
      break;
    }
    if (entry.fn) {
      entry.fn->call(rt, args_ptr, js_args.size());
    }
  }
}

struct BtsSparkGuard {
  std::shared_ptr<BtsSparkState> state;

  explicit BtsSparkGuard(std::shared_ptr<BtsSparkState> s)
      : state(std::move(s)) {}

  ~BtsSparkGuard() {
    if (!state) {
      return;
    }
    state->alive.store(false, std::memory_order_release);

    std::vector<uintptr_t> handles_to_erase;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      handles_to_erase.reserve(state->pending_promises.size());
      for (const auto& kv : state->pending_promises) {
        handles_to_erase.push_back(kv.first);
      }
      // Drop all JSI Function handles on the JS thread while Runtime is alive.
      state->pending_promises.clear();
      state->stream_listeners.clear();
      state->runtime = nullptr;
    }

    auto& reg = VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    for (uintptr_t handle : handles_to_erase) {
      reg.pending_promises.erase(handle);
    }
    for (auto it = reg.bts_contexts.begin(); it != reg.bts_contexts.end();) {
      auto locked = it->lock();
      if (!locked || locked.get() == state.get()) {
        it = reg.bts_contexts.erase(it);
      } else {
        ++it;
      }
    }
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Public C++ registration entrypoints
// ---------------------------------------------------------------------------

void RegisterMtsSparkOps(LEPUSContext* ctx, int32_t instance_id,
                         fml::RefPtr<fml::TaskRunner> task_runner,
                         std::function<void()> flush_cb) {
  if (ctx == nullptr) {
    return;
  }

  {
    auto& reg = VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    auto it = reg.mts_contexts.find(ctx);
    if (it != reg.mts_contexts.end()) {
      auto& st = it->second;
      std::lock_guard<std::mutex> st_lock(st->mutex);
      st->instance_id = instance_id;
      if (task_runner) {
        st->task_runner = std::move(task_runner);
      }
      if (flush_cb) {
        st->flush_cb = std::move(flush_cb);
      }
    } else {
      auto st = std::make_shared<MtsSparkState>();
      st->ctx = ctx;
      st->instance_id = instance_id;
      st->task_runner = std::move(task_runner);
      st->flush_cb = std::move(flush_cb);
      reg.mts_contexts.emplace(ctx, std::move(st));
    }
  }

  const bool is_gc = LEPUS_IsGCMode(ctx) != 0;
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  HandleScope scope(ctx, &global, HANDLE_TYPE_LEPUS_VALUE);

  LEPUSValue volta_obj = LEPUS_NewObject(ctx);
  scope.PushHandle(&volta_obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetPropertyStr(ctx, volta_obj, "op",
                       LEPUS_NewCFunction(ctx, &MtsVoltaOp, "op", 5));
  LEPUS_SetPropertyStr(
      ctx, volta_obj, "callSync",
      LEPUS_NewCFunction(ctx, &MtsVoltaCallSync, "callSync", 1));
  LEPUS_SetPropertyStr(
      ctx, volta_obj, "onStream",
      LEPUS_NewCFunction(ctx, &MtsVoltaOnStream, "onStream", 2));
  LEPUS_SetPropertyStr(ctx, global, "__volta", volta_obj);

  InstallMtsCrypto(ctx, global);

  if (!is_gc) {
    LEPUS_FreeValue(ctx, global);
  }
}

void BindMtsSparkContext(LEPUSContext* ctx, int32_t instance_id,
                         fml::RefPtr<fml::TaskRunner> task_runner,
                         std::function<void()> flush_cb) {
  if (ctx == nullptr) {
    return;
  }
  auto state = FindMtsState(ctx);
  if (!state) {
    return;
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  state->instance_id = instance_id;
  if (task_runner) {
    state->task_runner = std::move(task_runner);
  }
  if (flush_cb) {
    state->flush_cb = std::move(flush_cb);
  }
}

void UnregisterMtsSparkOps(LEPUSContext* ctx) {
  if (ctx == nullptr) {
    return;
  }
  std::shared_ptr<MtsSparkState> state;
  {
    auto& reg = VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    auto it = reg.mts_contexts.find(ctx);
    if (it == reg.mts_contexts.end()) {
      return;
    }
    state = std::move(it->second);
    reg.mts_contexts.erase(it);
  }
  state->alive.store(false, std::memory_order_release);
  std::unordered_map<int32_t, std::vector<std::shared_ptr<MtsListenerEntry>>>
      listeners_to_release;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    listeners_to_release.swap(state->stream_listeners);
    state->flush_cb = nullptr;
    state->ctx = nullptr;
  }
  for (auto& kv : listeners_to_release) {
    for (auto& entry : kv.second) {
      if (entry) {
        entry->Release();
      }
    }
  }
}

std::shared_ptr<void> RegisterBtsSparkOps(
    runtime::js::Runtime& runtime, runtime::js::Object& global,
    fml::RefPtr<fml::TaskRunner> task_runner, int32_t instance_id) {
  auto state = std::make_shared<BtsSparkState>();
  state->runtime = &runtime;
  state->instance_id = instance_id;
  state->task_runner = std::move(task_runner);

  {
    auto& reg = VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    reg.bts_contexts.push_back(state);
  }

  runtime::js::Object volta_obj = runtime::js::Object::createFromHostObject(
      runtime, std::make_shared<VoltaBtsHostObject>(state));
  global.setProperty(runtime, "__volta", std::move(volta_obj));

  InstallBtsCrypto(runtime, global);

  return std::make_shared<BtsSparkGuard>(std::move(state));
}

}  // namespace volta
}  // namespace lynx

// ---------------------------------------------------------------------------
// Public C ABI entrypoints
// ---------------------------------------------------------------------------

extern "C" {

void volta_set_host_vtable(const volta_host_vtable_t* vtable) {
  auto& reg = lynx::volta::VoltaRegistry::Instance();
  std::lock_guard<std::mutex> lock(reg.vtable_mutex);
  if (vtable == nullptr) {
    reg.vtable = volta_host_vtable_t{};
    reg.has_vtable = false;
  } else {
    reg.vtable = *vtable;
    reg.has_vtable = true;
  }
}

int32_t volta_emit_stream_event(int32_t instance_id, int32_t evt_code,
                                const volta_val_t* payload,
                                uint32_t payload_argc) {
  auto owned_payload = std::make_shared<std::vector<lynx::volta::OwnedVoltaVal>>();
  if (payload != nullptr && payload_argc > 0) {
    owned_payload->reserve(payload_argc);
    for (uint32_t i = 0; i < payload_argc; ++i) {
      owned_payload->push_back(lynx::volta::OwnedVoltaVal::CopyFrom(&payload[i]));
    }
  }

  std::vector<std::pair<std::weak_ptr<lynx::volta::MtsSparkState>,
                        lynx::fml::RefPtr<lynx::fml::TaskRunner>>>
      mts_targets;
  std::vector<std::pair<std::weak_ptr<lynx::volta::BtsSparkState>,
                        lynx::fml::RefPtr<lynx::fml::TaskRunner>>>
      bts_targets;

  {
    auto& reg = lynx::volta::VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    for (const auto& kv : reg.mts_contexts) {
      const auto& st = kv.second;
      if (!st || !st->alive.load(std::memory_order_acquire)) {
        continue;
      }
      std::lock_guard<std::mutex> st_lock(st->mutex);
      if (instance_id >= 0 && st->instance_id != instance_id) {
        continue;
      }
      if (st->stream_listeners.find(evt_code) != st->stream_listeners.end()) {
        mts_targets.emplace_back(st, st->task_runner);
      }
    }

    for (auto it = reg.bts_contexts.begin(); it != reg.bts_contexts.end();) {
      auto st = it->lock();
      if (!st || !st->alive.load(std::memory_order_acquire)) {
        it = reg.bts_contexts.erase(it);
        continue;
      }
      ++it;
      if (instance_id >= 0 && st->instance_id != instance_id) {
        continue;
      }
      std::lock_guard<std::mutex> st_lock(st->mutex);
      if (st->stream_listeners.find(evt_code) != st->stream_listeners.end()) {
        bts_targets.emplace_back(st, st->task_runner);
      }
    }
  }

  int32_t dispatched = 0;
  for (auto& target : mts_targets) {
    ++dispatched;
    auto weak_st = std::move(target.first);
    auto runner = std::move(target.second);
    if (runner) {
      runner->PostTask([weak_st, evt_code, owned_payload]() {
        lynx::volta::DispatchMtsStreamOnEngineThread(weak_st, evt_code,
                                                     owned_payload);
      });
    } else {
      lynx::volta::DispatchMtsStreamOnEngineThread(weak_st, evt_code,
                                                   owned_payload);
    }
  }

  for (auto& target : bts_targets) {
    ++dispatched;
    auto weak_st = std::move(target.first);
    auto runner = std::move(target.second);
    if (runner) {
      runner->PostTask([weak_st, evt_code, owned_payload]() {
        lynx::volta::DispatchBtsStreamOnJsThread(weak_st, evt_code,
                                                 owned_payload);
      });
    } else {
      lynx::volta::DispatchBtsStreamOnJsThread(weak_st, evt_code,
                                               owned_payload);
    }
  }

  return dispatched > 0 ? 1 : 0;
}

void volta_complete_async(void* promise_ctx, int32_t status_code,
                          const volta_val_t* result_or_err_msg) {
  if (promise_ctx == nullptr) {
    return;
  }
  const uintptr_t handle = reinterpret_cast<uintptr_t>(promise_ctx);
  std::weak_ptr<lynx::volta::BtsSparkState> weak_state;
  {
    auto& reg = lynx::volta::VoltaRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.contexts_mutex);
    auto it = reg.pending_promises.find(handle);
    if (it == reg.pending_promises.end()) {
      return;
    }
    weak_state = std::move(it->second);
    reg.pending_promises.erase(it);
  }

  auto state = weak_state.lock();
  if (!state || !state->alive.load(std::memory_order_acquire)) {
    return;
  }

  auto owned = std::make_shared<lynx::volta::OwnedVoltaVal>(
      lynx::volta::OwnedVoltaVal::CopyFrom(result_or_err_msg));
  auto runner = state->task_runner;

  auto settle = [weak_state, handle, status_code, owned]() {
    auto st = weak_state.lock();
    if (!st || !st->alive.load(std::memory_order_acquire) ||
        st->runtime == nullptr) {
      return;
    }
    lynx::volta::BtsPendingPromise entry;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      auto it = st->pending_promises.find(handle);
      if (it == st->pending_promises.end()) {
        return;
      }
      entry = std::move(it->second);
      st->pending_promises.erase(it);
    }

    lynx::runtime::js::Runtime& rt = *st->runtime;
    lynx::runtime::js::Scope scope(rt);
    if (status_code == 0) {
      std::deque<std::vector<volta_val_t>> view_arena;
      volta_val_t view = lynx::volta::BuildView(*owned, view_arena);
      lynx::runtime::js::Value js_val = lynx::volta::VoltaValToJsi(rt, view);
      if (entry.resolve) {
        entry.resolve->call(rt, js_val);
      }
    } else {
      std::string msg =
          (owned->tag == VOLTA_VAL_UTF8)
              ? owned->utf8
              : ("Volta async op failed (" + std::to_string(status_code) + ")");
      lynx::runtime::js::Value err =
          lynx::volta::CreateJsiErrorWithCode(rt, msg, status_code);
      if (entry.reject) {
        entry.reject->call(rt, err);
      }
    }
  };

  if (runner) {
    runner->PostTask(std::move(settle));
  } else {
    settle();
  }
}

}  // extern "C"
