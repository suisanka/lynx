// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef CORE_VOLTA_VOLTA_SPARK_OPS_H_
#define CORE_VOLTA_VOLTA_SPARK_OPS_H_

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define VOLTA_SPARK_EXPORT __attribute__((visibility("default")))
#else
#define VOLTA_SPARK_EXPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum VoltaValTag {
  VOLTA_VAL_NULL = 0,
  VOLTA_VAL_BOOL = 1,
  VOLTA_VAL_I32 = 2,
  VOLTA_VAL_F64 = 3,
  VOLTA_VAL_UTF8 = 4,
  VOLTA_VAL_BYTES = 5,
  VOLTA_VAL_TUPLE = 6,
} VoltaValTag;

typedef struct volta_val_t volta_val_t;

struct volta_val_t {
  uint8_t tag;  // VoltaValTag
  uint32_t len;
  union {
    int32_t i32;
    double f64;
    const uint8_t* ptr;
    const volta_val_t* items;
  } u;
};

typedef void (*volta_release_val_fn)(volta_val_t* val);

typedef void (*volta_async_resolve_fn)(void* promise_ctx, int32_t status_code,
                                       const volta_val_t* result_or_err_msg);

typedef struct volta_host_vtable_t {
  int32_t (*op)(int32_t instance_id, int32_t op_id, int32_t a0, int32_t a1,
                int32_t a2, int32_t a3);
  int32_t (*call_sync)(int32_t instance_id, int32_t op_id,
                       const volta_val_t* argv, uint32_t argc,
                       volta_val_t* out_ret, volta_release_val_fn* out_release);
  void (*call_async)(int32_t instance_id, int32_t op_id,
                     const volta_val_t* argv, uint32_t argc, void* promise_ctx,
                     volta_async_resolve_fn complete);
} volta_host_vtable_t;

VOLTA_SPARK_EXPORT void volta_set_host_vtable(
    const volta_host_vtable_t* vtable);

// Emits a native stream event to subscribed MTS and BTS listeners for
// `instance_id` (or all instances when `instance_id < 0`). Returns non-zero if
// at least one context was targeted.
VOLTA_SPARK_EXPORT int32_t volta_emit_stream_event(int32_t instance_id,
                                                   int32_t evt_code,
                                                   const volta_val_t* payload,
                                                   uint32_t payload_argc);

VOLTA_SPARK_EXPORT void volta_complete_async(
    void* promise_ctx, int32_t status_code,
    const volta_val_t* result_or_err_msg);

#ifdef __cplusplus
}  // extern "C"

#include <functional>
#include <memory>

#include "base/include/fml/task_runner.h"

struct LEPUSContext;

namespace lynx {
namespace runtime {
namespace js {
class Object;
class Runtime;
}  // namespace js
}  // namespace runtime

namespace volta {

// Installs `__volta` (`op`, `callSync`, `onStream`) and `globalThis.crypto`
// (`getRandomValues`, `randomUUID`) onto a PrimJS MTS `LEPUSContext`.
void RegisterMtsSparkOps(LEPUSContext* ctx, int32_t instance_id,
                         fml::RefPtr<fml::TaskRunner> task_runner = nullptr,
                         std::function<void()> flush_cb = nullptr);

// Updates the bound instance_id / engine task runner for an already-registered
// MTS context (e.g. when a pooled QuickContext attaches to a TemplateAssembler).
void BindMtsSparkContext(LEPUSContext* ctx, int32_t instance_id,
                         fml::RefPtr<fml::TaskRunner> task_runner = nullptr,
                         std::function<void()> flush_cb = nullptr);

// Unregisters an MTS context and releases all rooted JS listener references
// before `LEPUS_FreeContext` runs.
void UnregisterMtsSparkOps(LEPUSContext* ctx);

// Installs `__volta` (`op`, `callSync`, `callAsync`, `onStream`) and
// `globalThis.crypto` (`getRandomValues`, `randomUUID`) onto a BTS JSI runtime.
// The returned RAII guard unregisters the runtime and clears all JS handles on
// destruction (which MUST occur on the JS thread before `runtime` is freed).
std::shared_ptr<void> RegisterBtsSparkOps(
    runtime::js::Runtime& runtime, runtime::js::Object& global,
    fml::RefPtr<fml::TaskRunner> task_runner, int32_t instance_id);

}  // namespace volta
}  // namespace lynx

#endif  // __cplusplus

#endif  // CORE_VOLTA_VOLTA_SPARK_OPS_H_
