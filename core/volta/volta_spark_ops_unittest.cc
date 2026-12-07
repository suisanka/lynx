// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "core/volta/volta_spark_ops.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <regex>
#include <string>
#include <vector>

#include "core/base/threading/task_runner_manufactor.h"
#include "core/public/page_options.h"
#include "core/renderer/dom/element_manager.h"
#include "core/renderer/tasm/react/testing/mock_painting_context.h"
#include "core/renderer/template_assembler.h"
#include "core/runtime/js/jsi/jsi.h"
#include "core/runtime/lepus/bindings/renderer.h"
#include "core/runtime/lepusng/quick_context.h"
#include "core/shell/runtime/mts/mts_runtime.h"
#include "core/shell/testing/mock_tasm_delegate.h"
#include "quickjs/include/quickjs.h"
#include "testing/utils/make_js_runtime.h"
#include "third_party/googletest/googletest/include/gtest/gtest.h"

namespace lynx {
namespace volta {
namespace test {
namespace {

struct MockHostState {
  int32_t last_instance_id = -999;
  int32_t last_op_id = -999;
  int32_t last_a0 = 0;
  int32_t last_a1 = 0;
  int32_t last_a2 = 0;
  int32_t last_a3 = 0;
  std::atomic<int> release_count{0};
  void* last_promise_ctx = nullptr;
  int32_t last_async_op_id = -1;
  std::string last_async_arg0;
};

MockHostState* g_mock = nullptr;

void ReleaseMockVal(volta_val_t* val) {
  if (g_mock != nullptr) {
    g_mock->release_count.fetch_add(1, std::memory_order_relaxed);
  }
  if (val == nullptr) {
    return;
  }
  switch (val->tag) {
    case VOLTA_VAL_UTF8:
    case VOLTA_VAL_BYTES:
      delete[] val->u.ptr;
      val->u.ptr = nullptr;
      break;
    case VOLTA_VAL_TUPLE:
      if (val->u.items != nullptr) {
        auto* items = const_cast<volta_val_t*>(val->u.items);
        for (uint32_t i = 0; i < val->len; ++i) {
          if (items[i].tag == VOLTA_VAL_UTF8 ||
              items[i].tag == VOLTA_VAL_BYTES) {
            delete[] items[i].u.ptr;
          }
        }
        delete[] items;
        val->u.items = nullptr;
      }
      break;
    default:
      break;
  }
}

uint8_t* AllocCopy(const void* data, size_t len) {
  auto* buf = new uint8_t[len > 0 ? len : 1];
  if (len > 0) {
    std::memcpy(buf, data, len);
  }
  return buf;
}

int32_t MockOp(int32_t instance_id, int32_t op_id, int32_t a0, int32_t a1,
               int32_t a2, int32_t a3) {
  if (g_mock != nullptr) {
    g_mock->last_instance_id = instance_id;
    g_mock->last_op_id = op_id;
    g_mock->last_a0 = a0;
    g_mock->last_a1 = a1;
    g_mock->last_a2 = a2;
    g_mock->last_a3 = a3;
  }
  return op_id * 1000 + a0 + a1 + a2 + a3;
}

// Op IDs for MockCallSync:
//   1: echo arg0 (null/bool/i32/f64/utf8/bytes)
//   2: return tuple [instance_id, true, 3.5, "ok", bytes{1,2,3}]
//   3: return error code -77 with message "sync boom"
int32_t MockCallSync(int32_t instance_id, int32_t op_id,
                     const volta_val_t* argv, uint32_t argc,
                     volta_val_t* out_ret, volta_release_val_fn* out_release) {
  if (g_mock != nullptr) {
    g_mock->last_instance_id = instance_id;
    g_mock->last_op_id = op_id;
  }
  if (op_id == 1) {
    if (argc == 0 || argv[0].tag == VOLTA_VAL_NULL) {
      out_ret->tag = VOLTA_VAL_NULL;
      return 0;
    }
    *out_ret = argv[0];
    if (argv[0].tag == VOLTA_VAL_UTF8 || argv[0].tag == VOLTA_VAL_BYTES) {
      out_ret->u.ptr = AllocCopy(argv[0].u.ptr, argv[0].len);
      *out_release = &ReleaseMockVal;
    }
    return 0;
  }
  if (op_id == 2) {
    auto* items = new volta_val_t[5];
    items[0] = volta_val_t{};
    items[0].tag = VOLTA_VAL_I32;
    items[0].u.i32 = instance_id;

    items[1] = volta_val_t{};
    items[1].tag = VOLTA_VAL_BOOL;
    items[1].u.i32 = 1;

    items[2] = volta_val_t{};
    items[2].tag = VOLTA_VAL_F64;
    items[2].u.f64 = 3.5;

    const char* s = "ok";
    items[3] = volta_val_t{};
    items[3].tag = VOLTA_VAL_UTF8;
    items[3].len = 2;
    items[3].u.ptr = AllocCopy(s, 2);

    const uint8_t b[3] = {1, 2, 3};
    items[4] = volta_val_t{};
    items[4].tag = VOLTA_VAL_BYTES;
    items[4].len = 3;
    items[4].u.ptr = AllocCopy(b, 3);

    out_ret->tag = VOLTA_VAL_TUPLE;
    out_ret->len = 5;
    out_ret->u.items = items;
    *out_release = &ReleaseMockVal;
    return 0;
  }
  if (op_id == 3) {
    const char* msg = "sync boom";
    out_ret->tag = VOLTA_VAL_UTF8;
    out_ret->len = static_cast<uint32_t>(std::strlen(msg));
    out_ret->u.ptr = AllocCopy(msg, out_ret->len);
    *out_release = &ReleaseMockVal;
    return -77;
  }
  out_ret->tag = VOLTA_VAL_NULL;
  return 0;
}

void MockCallAsync(int32_t instance_id, int32_t op_id, const volta_val_t* argv,
                   uint32_t argc, void* promise_ctx,
                   volta_async_resolve_fn /*complete*/) {
  if (g_mock != nullptr) {
    g_mock->last_instance_id = instance_id;
    g_mock->last_async_op_id = op_id;
    g_mock->last_promise_ctx = promise_ctx;
    if (argc > 0 && argv[0].tag == VOLTA_VAL_UTF8 && argv[0].u.ptr != nullptr) {
      g_mock->last_async_arg0.assign(
          reinterpret_cast<const char*>(argv[0].u.ptr), argv[0].len);
    } else {
      g_mock->last_async_arg0.clear();
    }
  }
}

bool IsValidUuidV4(const std::string& uuid) {
  static const std::regex kUuidV4(
      "^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$");
  return std::regex_match(uuid, kUuidV4);
}

class VoltaSparkOpsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    mock_ = std::make_unique<MockHostState>();
    g_mock = mock_.get();
    volta_host_vtable_t vt{&MockOp, &MockCallSync, &MockCallAsync};
    volta_set_host_vtable(&vt);
  }

  void TearDown() override {
    volta_set_host_vtable(nullptr);
    g_mock = nullptr;
    mock_.reset();
  }

  std::unique_ptr<MockHostState> mock_;
};

TEST_F(VoltaSparkOpsTest, MtsOpCallSyncStreamAndCrypto) {
  lepus::QuickContext qctx(nullptr, false, 0, tasm::PageOptions(42));
  int flush_count = 0;
  RegisterMtsSparkOps(qctx.context(), 42, nullptr, [&]() { ++flush_count; });

  lepus::Value eval_ret;
  const char* script = R"(
    var opRes = __volta.op(7, 1, 2, 3, 4);
    var opDefault = __volta.op(5, 10);
    var rNull = __volta.callSync(1, null);
    var rUndef = __volta.callSync(1, undefined);
    var rBool = __volta.callSync(1, true);
    var rInt = __volta.callSync(1, -12345);
    var rDouble = __volta.callSync(1, 3.25);
    var rStr = __volta.callSync(1, "hello-volta");
    var full = new Uint8Array([9, 10, 20, 30, 99]);
    var sub = full.subarray(1, 4);
    var rBytes = __volta.callSync(1, sub);
    var rTuple = __volta.callSync(2);

    var errCode = 0;
    var errMsg = "";
    try {
      __volta.callSync(3);
    } catch (e) {
      errCode = e.code;
      errMsg = e.message;
    }

    var events1 = [];
    var events2 = [];
    var unsub1 = __volta.onStream(101, function(a, b, c) {
      events1.push([a, b, c.length, c[0], c[1]]);
    });
    var unsub2 = __volta.onStream(101, function(a, b) {
      events2.push(a + ":" + b);
    });

    var randBuf = new Uint8Array(32);
    var sameBuf = crypto.getRandomValues(randBuf);
    var nonZero = false;
    for (var i = 0; i < randBuf.length; ++i) {
      if (randBuf[i] !== 0) { nonZero = true; break; }
    }
    var floatRejected = false;
    try {
      crypto.getRandomValues(new Float32Array(4));
    } catch (e) {
      floatRejected = true;
    }
    var quotaRejected = false;
    try {
      crypto.getRandomValues(new Uint8Array(65537));
    } catch (e) {
      quotaRejected = true;
    }
    var uuid1 = crypto.randomUUID();
    var uuid2 = crypto.randomUUID();

    function checkAll() {
      return (
        opRes === 7010 &&
        opDefault === 5010 &&
        rNull === null &&
        rUndef === null &&
        rBool === true &&
        rInt === -12345 &&
        rDouble === 3.25 &&
        rStr === "hello-volta" &&
        rBytes instanceof Uint8Array &&
        rBytes.length === 3 &&
        rBytes[0] === 10 && rBytes[1] === 20 && rBytes[2] === 30 &&
        Array.isArray(rTuple) &&
        rTuple.length === 5 &&
        rTuple[0] === 42 &&
        rTuple[1] === true &&
        rTuple[2] === 3.5 &&
        rTuple[3] === "ok" &&
        rTuple[4] instanceof Uint8Array &&
        rTuple[4][0] === 1 && rTuple[4][2] === 3 &&
        errCode === -77 &&
        errMsg === "sync boom" &&
        sameBuf === randBuf &&
        nonZero &&
        floatRejected &&
        quotaRejected &&
        uuid1 !== uuid2
      );
    }
    function getUuid1() { return uuid1; }
    function getEventCounts() { return events1.length * 100 + events2.length; }
    function getFirstPayload() { return events1[0][0] + "|" + events1[0][1] + "|" + events1[0][2] + "|" + events1[0][3] + "|" + events1[0][4]; }
    function unsubscribeFirst() { unsub1(); unsub1(); }
  )";

  ASSERT_TRUE(qctx.EvalBuf(script, std::strlen(script), eval_ret, "mts.js"));

  LEPUSValue ok = qctx.GetAndCall("checkAll", nullptr, 0);
  EXPECT_TRUE(LEPUS_ToBool(qctx.context(), ok));
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeValue(qctx.context(), ok);
  }

  LEPUSValue u1 = qctx.GetAndCall("getUuid1", nullptr, 0);
  const char* u1_cstr = LEPUS_ToCString(qctx.context(), u1);
  ASSERT_NE(u1_cstr, nullptr);
  EXPECT_TRUE(IsValidUuidV4(u1_cstr));
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeCString(qctx.context(), u1_cstr);
    LEPUS_FreeValue(qctx.context(), u1);
  }

  // Host release callback must have fired for string, bytes, tuple, and error.
  EXPECT_EQ(mock_->release_count.load(), 4);

  // Emit stream event to wrong instance -> must not fire.
  volta_val_t payload[3] = {};
  payload[0].tag = VOLTA_VAL_I32;
  payload[0].u.i32 = 9;
  const char* msg = "frame";
  payload[1].tag = VOLTA_VAL_UTF8;
  payload[1].len = 5;
  payload[1].u.ptr = reinterpret_cast<const uint8_t*>(msg);
  const uint8_t raw[2] = {0xAA, 0xBB};
  payload[2].tag = VOLTA_VAL_BYTES;
  payload[2].len = 2;
  payload[2].u.ptr = raw;

  EXPECT_EQ(volta_emit_stream_event(99, 101, payload, 3), 0);
  EXPECT_EQ(flush_count, 0);

  // Emit stream event to matching instance 42 -> both listeners fire, 1 flush!
  EXPECT_EQ(volta_emit_stream_event(42, 101, payload, 3), 1);
  EXPECT_EQ(flush_count, 1);

  LEPUSValue counts = qctx.GetAndCall("getEventCounts", nullptr, 0);
  EXPECT_EQ(LEPUS_VALUE_GET_INT(counts), 101);
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeValue(qctx.context(), counts);
  }

  LEPUSValue first = qctx.GetAndCall("getFirstPayload", nullptr, 0);
  const char* first_str = LEPUS_ToCString(qctx.context(), first);
  ASSERT_NE(first_str, nullptr);
  EXPECT_STREQ(first_str, "9|frame|2|170|187");
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeCString(qctx.context(), first_str);
    LEPUS_FreeValue(qctx.context(), first);
  }

  // Idempotent unsubscribe removes only listener 1.
  LEPUSValue u = qctx.GetAndCall("unsubscribeFirst", nullptr, 0);
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeValue(qctx.context(), u);
  }

  // Broadcast (-1) reaches instance 42; only listener 2 fires, 1 flush.
  EXPECT_EQ(volta_emit_stream_event(-1, 101, payload, 3), 1);
  EXPECT_EQ(flush_count, 2);

  LEPUSValue counts2 = qctx.GetAndCall("getEventCounts", nullptr, 0);
  EXPECT_EQ(LEPUS_VALUE_GET_INT(counts2), 102);
  if (!qctx.GetGCFlag()) {
    LEPUS_FreeValue(qctx.context(), counts2);
  }
}

TEST_F(VoltaSparkOpsTest, BtsOpCallSyncCallAsyncStreamCryptoAndTeardownSafety) {
  auto rt = ::testing::utils::makeJSRuntime();
  ASSERT_NE(rt, nullptr);
  rt->SetEnableJsBindingApiThrowException(true);

  void* late_promise_ctx = nullptr;
  {
    runtime::js::Scope scope(*rt);
    runtime::js::Object global = rt->global();
    // Pre-seed globalThis.crypto with a custom property to verify preservation.
    auto eval_pre = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(
            "globalThis.crypto = { customProp: 123 };"),
        "pre.js");
    ASSERT_TRUE(eval_pre.has_value());

    auto guard = RegisterBtsSparkOps(*rt, global, nullptr, 77);

    const char* script = R"(
      globalThis.__res = {};
      __res.op = __volta.op(3, 1, 2, 3, 4);
      __res.sNull = __volta.callSync(1, null);
      __res.sBool = __volta.callSync(1, false);
      __res.sInt = __volta.callSync(1, 98765);
      __res.sDouble = __volta.callSync(1, 2.75);
      __res.sStr = __volta.callSync(1, "bts-utf8");
      const src = new Uint8Array([0, 7, 8, 9, 0]);
      __res.sBytes = __volta.callSync(1, src.subarray(1, 4));
      __res.sTuple = __volta.callSync(2);

      __res.resolvedVal = null;
      __res.rejectedCode = 0;
      __res.rejectedMsg = "";
      __res.rejectedIsError = false;

      __volta.callAsync(10, "ok-req").then((v) => {
        __res.resolvedVal = v;
      });
    )";
    auto eval_res = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(script), "bts.js");
    ASSERT_TRUE(eval_res.has_value());

    // Resolve first async promise.
    ASSERT_NE(mock_->last_promise_ctx, nullptr);
    EXPECT_EQ(mock_->last_instance_id, 77);
    EXPECT_EQ(mock_->last_async_op_id, 10);
    EXPECT_EQ(mock_->last_async_arg0, "ok-req");

    void* first_ctx = mock_->last_promise_ctx;
    const char* ok_str = "async-ok";
    volta_val_t ok_val{};
    ok_val.tag = VOLTA_VAL_UTF8;
    ok_val.len = static_cast<uint32_t>(std::strlen(ok_str));
    ok_val.u.ptr = reinterpret_cast<const uint8_t*>(ok_str);
    volta_complete_async(first_ctx, 0, &ok_val);
    // Double-resolve must be a safe no-op.
    volta_complete_async(first_ctx, 0, &ok_val);

    // Trigger second async promise and reject it with code -42.
    auto eval_rej = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(R"(
          __volta.callAsync(11, "err-req").catch((e) => {
            __res.rejectedIsError = e instanceof Error;
            __res.rejectedCode = e.code;
            __res.rejectedMsg = e.message;
          });
        )"),
        "bts_rej.js");
    ASSERT_TRUE(eval_rej.has_value());
    ASSERT_NE(mock_->last_promise_ctx, nullptr);
    const char* err_str = "boom";
    volta_val_t err_val{};
    err_val.tag = VOLTA_VAL_UTF8;
    err_val.len = static_cast<uint32_t>(std::strlen(err_str));
    err_val.u.ptr = reinterpret_cast<const uint8_t*>(err_str);
    volta_complete_async(mock_->last_promise_ctx, -42, &err_val);

    // Subscribe to BTS stream event and verify delivery + unsubscribe.
    auto eval_stream = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(R"(
          __res.streamLog = [];
          globalThis.__unsub = __volta.onStream(202, (a, b) => {
            __res.streamLog.push(a + ":" + b);
          });
        )"),
        "bts_stream.js");
    ASSERT_TRUE(eval_stream.has_value());

    volta_val_t sp[2] = {};
    sp[0].tag = VOLTA_VAL_I32;
    sp[0].u.i32 = 5;
    const char* sp_msg = "ws";
    sp[1].tag = VOLTA_VAL_UTF8;
    sp[1].len = 2;
    sp[1].u.ptr = reinterpret_cast<const uint8_t*>(sp_msg);
    EXPECT_EQ(volta_emit_stream_event(77, 202, sp, 2), 1);

    auto eval_unsub = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>("__unsub(); __unsub();"),
        "bts_unsub.js");
    ASSERT_TRUE(eval_unsub.has_value());
    EXPECT_EQ(volta_emit_stream_event(77, 202, sp, 2), 0);

    // Check crypto + all assertions (returns "OK" or exact failing check).
    auto check = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(R"(
          (function() {
            const u = new Uint8Array(16);
            const ret = crypto.getRandomValues(u);
            let hasNonZero = false;
            for (let i = 0; i < u.length; ++i) {
              if (u[i] !== 0) { hasNonZero = true; break; }
            }
            let floatErr = false;
            try { crypto.getRandomValues(new Float64Array(2)); } catch (e) { floatErr = true; }
            let quotaErr = false;
            try { crypto.getRandomValues(new Uint8Array(65537)); } catch (e) { quotaErr = true; }
            let syncErr = false;
            try { __volta.callSync(3); } catch (e) { syncErr = String(e.message || e).indexOf("sync boom") >= 0; }
            globalThis.__btsUuid = crypto.randomUUID();
            const checks = [
              ["op", __res.op === 3010],
              ["sNull", __res.sNull === null],
              ["sBool", __res.sBool === false],
              ["sInt", __res.sInt === 98765],
              ["sDouble", __res.sDouble === 2.75],
              ["sStr", __res.sStr === "bts-utf8"],
              ["sBytesInstance", __res.sBytes instanceof Uint8Array],
              ["sBytesLen", __res.sBytes.length === 3],
              ["sBytesData", __res.sBytes[0] === 7 && __res.sBytes[2] === 9],
              ["sTupleArr", Array.isArray(__res.sTuple)],
              ["sTuple0", __res.sTuple[0] === 77],
              ["sTuple3", __res.sTuple[3] === "ok"],
              ["resolvedVal", __res.resolvedVal === "async-ok"],
              ["rejectedIsError", __res.rejectedIsError === true],
              ["rejectedCode", __res.rejectedCode === -42],
              ["rejectedMsg", __res.rejectedMsg === "boom"],
              ["streamLen", __res.streamLog.length === 1],
              ["stream0", __res.streamLog[0] === "5:ws"],
              ["customProp", crypto.customProp === 123],
              ["retSame", ret === u],
              ["hasNonZero", hasNonZero],
              ["floatErr", floatErr],
              ["quotaErr", quotaErr],
              ["syncErr", syncErr],
            ];
            for (let i = 0; i < checks.length; ++i) {
              if (!checks[i][1]) return "FAIL:" + checks[i][0];
            }
            return "OK";
          })()
        )"),
        "bts_check.js");
    ASSERT_TRUE(check.has_value());
    ASSERT_TRUE(check->isString());
    EXPECT_EQ(check->getString(*rt).utf8(*rt), "OK");

    auto uuid_val = global.getProperty(*rt, "__btsUuid");
    ASSERT_TRUE(uuid_val.has_value() && uuid_val->isString());
    EXPECT_TRUE(IsValidUuidV4(uuid_val->getString(*rt).utf8(*rt)));

    // Start a 3rd async call that will only resolve AFTER teardown.
    auto eval_late = rt->evaluateJavaScript(
        std::make_shared<runtime::js::StringBuffer>(
            "__volta.callAsync(12, 'late');"),
        "bts_late.js");
    ASSERT_TRUE(eval_late.has_value());
    late_promise_ctx = mock_->last_promise_ctx;
    ASSERT_NE(late_promise_ctx, nullptr);
    // `guard` leaves scope here, unregistering BTS ops before `rt` is freed.
  }

  // Destroy runtime completely, then fire late async resolve & stream emit.
  rt.reset();
  volta_val_t late_val{};
  late_val.tag = VOLTA_VAL_I32;
  late_val.u.i32 = 1;
  volta_complete_async(late_promise_ctx, 0, &late_val);
  EXPECT_EQ(volta_emit_stream_event(77, 202, &late_val, 1), 0);
}

TEST_F(VoltaSparkOpsTest, MulticastAddAndRemoveEventListener) {
  base::UIThread::Init();
  tasm::LynxEnvConfig env_config(1080, 1920, 1.f, 1.f);
  auto delegate =
      std::make_unique<::testing::NiceMock<tasm::test::MockTasmDelegate>>();
  auto manager = std::make_unique<tasm::ElementManager>(
      std::make_unique<tasm::MockPaintingContext>(), delegate.get(),
      env_config);
  auto tasm = std::make_unique<tasm::TemplateAssembler>(
      *delegate, std::move(manager), delegate.get(), 1);

  auto mts = runtime::MTSRuntime::CreateContext(
      runtime::ContextType::LepusNGContextType, false, 0, tasm::PageOptions(1));
  ASSERT_NE(mts, nullptr);
  tasm::Renderer::RegisterBuiltin(mts.get(), tasm::ArchOption::FIBER_ARCH);

  auto card = tasm->FindEntry(tasm::DEFAULT_ENTRY_NAME);
  ASSERT_NE(card, nullptr);
  card->SetVm(mts);
  card->SetTemplateAssembler(tasm.get());

  auto* qctx = runtime::MTSRuntime::ToQuickContext(mts.get());
  ASSERT_NE(qctx, nullptr);

  const char* script = R"(
    var log = [];
    function fn1(p) {
      log.push("fn1:" + p);
      if (p === "remove-self") {
        _RemoveEventListener("spark:test", fn1);
      }
    }
    function fn2(p) {
      log.push("fn2:" + p);
    }
    function fn3(p) {
      log.push("fn3:" + p);
    }
    _AddEventListener("spark:test", fn1);
    _AddEventListener("spark:test", fn2);
    // Duplicate add of fn1 must be ignored.
    _AddEventListener("spark:test", fn1);

    function getLog() { return log.join(","); }
    function clearLog() { log = []; }
    function addThird() { _AddEventListener("spark:test", fn3); }
    function removeFn2() { _RemoveEventListener("spark:test", fn2); }
    function removeAllOneArg() { _RemoveEventListener("spark:test"); }
    function removeAllNull() { _RemoveEventListener("spark:test", null); }
  )";
  lepus::Value eval_ret;
  ASSERT_TRUE(qctx->EvalBuf(script, std::strlen(script), eval_ret, "ev.js"));

  auto read_log = [&]() -> std::string {
    LEPUSValue v = qctx->GetAndCall("getLog", nullptr, 0);
    const char* s = LEPUS_ToCString(qctx->context(), v);
    std::string out = s ? s : "";
    if (!qctx->GetGCFlag()) {
      LEPUS_FreeCString(qctx->context(), s);
      LEPUS_FreeValue(qctx->context(), v);
    }
    return out;
  };
  auto call_void = [&](const char* name) {
    LEPUSValue v = qctx->GetAndCall(name, nullptr, 0);
    if (!qctx->GetGCFlag()) {
      LEPUS_FreeValue(qctx->context(), v);
    }
  };

  // Both fn1 and fn2 fire once (deduplicated).
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("a"));
  EXPECT_EQ(read_log(), "fn1:a,fn2:a");

  // fn1 removes itself mid-dispatch; fn2 still runs on the snapshotted list.
  call_void("clearLog");
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("remove-self"));
  EXPECT_EQ(read_log(), "fn1:remove-self,fn2:remove-self");

  // Subsequent dispatch only invokes fn2.
  call_void("clearLog");
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("b"));
  EXPECT_EQ(read_log(), "fn2:b");

  // Add fn3, then remove fn2 explicitly -> only fn3 remains.
  call_void("addThird");
  call_void("removeFn2");
  call_void("clearLog");
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("c"));
  EXPECT_EQ(read_log(), "fn3:c");

  // Clear all via 1-arg _RemoveEventListener("spark:test").
  call_void("removeAllOneArg");
  call_void("clearLog");
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("d"));
  EXPECT_EQ(read_log(), "");

  // Re-add fn3, then clear all via null second argument.
  call_void("addThird");
  call_void("removeAllNull");
  tasm->SendGlobalEventToLepus("spark:test", lepus::Value("e"));
  EXPECT_EQ(read_log(), "");
}

}  // namespace
}  // namespace test
}  // namespace volta
}  // namespace lynx
