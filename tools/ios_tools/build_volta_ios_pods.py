#!/usr/bin/env python3
# Copyright 2026 The Lynx Authors. All rights reserved.
# Licensed under the Apache License Version 2.0 that can be found in the
# LICENSE file in the root directory of this source tree.

"""Build, verify, and package prebuilt Volta iOS CocoaPods XCFrameworks.

Supports two subcommands so CI can parallelize per-architecture compilation:
  1. `build-slice`: Builds Release static frameworks (`LynxServiceAPI`,
     `LynxBase`, `Lynx`) for a single SDK + arch (e.g. `iphoneos/arm64`,
     `iphonesimulator/arm64`, `iphonesimulator/x86_64`), verifies Volta C ABI
     symbols via `nm -gU`, and writes a tar.gz slice bundle.
  2. `package`: Merges the three slice bundles (`lipo` for universal simulator,
     `xcodebuild -create-xcframework`), re-verifies all three slices via
     `nm -gU`, packages the flat-root `lynx-ios-pods-<release_tag>.zip`, and
     runs a real `pod install` + `xcodebuild` Swift 6 / C smoke test (optionally
     against the prebuilt `primjs-ios-pods-*.zip` archive).
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys


IOS_BUILD_DEPLOYMENT_TARGET = "12.0"
FRAMEWORKS = ("LynxServiceAPI", "LynxBase", "Lynx")
DEVTOOL_FRAMEWORKS = ("BaseDevtool", "LynxDevtool", "LynxServiceDevtool")
DEVTOOL_BUNDLES = ("LynxDebugResources", "LynxBaseDevToolResources")
REQUIRED_VOLTA_SYMBOLS = (
    "_volta_set_host_vtable",
    "_volta_emit_stream_event",
    "_volta_complete_async",
)

# Weak C fallback definitions for PrimJS inspector/debugger symbols declared in
# devtool/js_inspect/quickjs/quickjs_internal/interface.h and quickjs.h
# (excluding SetDebugInfoOutside, which PrimJS/quickjs defines strongly).
# Linked statically into LynxDevtool.framework with __attribute__((weak)) so it
# resolves cleanly against Release PrimJS.xcframework (built without
# ENABLE_QUICKJS_DEBUGGER) while automatically yielding to strong symbols if a
# debugger-enabled PrimJS build is linked.
VOLTA_QJS_INSPECTOR_WEAK_STUBS_CC = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "devtool/js_inspect/quickjs/quickjs_internal/interface.h"

#define VOLTA_WEAK __attribute__((weak, visibility("default")))

extern "C" {
VOLTA_WEAK void QJSDebuggerInitialize(LEPUSContext *ctx) { (void)ctx; }
VOLTA_WEAK void QJSDebuggerFree(LEPUSContext *ctx) { (void)ctx; }
VOLTA_WEAK void ProcessPausedMessages(LEPUSContext *ctx, const char *message) {
  (void)ctx; (void)message;
}
VOLTA_WEAK void DoInspectorCheck(LEPUSContext *ctx) { (void)ctx; }
VOLTA_WEAK void SendConsoleAPICalledNotification(LEPUSContext *ctx, LEPUSValue *msg) {
  (void)ctx; (void)msg;
}
VOLTA_WEAK void SendScriptParsedNotification(LEPUSContext *ctx, LEPUSScriptSource *source) {
  (void)ctx; (void)source;
}
VOLTA_WEAK void SendScriptFailToParseNotification(LEPUSContext *ctx, LEPUSScriptSource *script) {
  (void)ctx; (void)script;
}
VOLTA_WEAK void PushAndProcessProtocolMessages(LEPUSDebuggerInfo *info, const char *msg) {
  (void)info; (void)msg;
}
VOLTA_WEAK void ProcessProtocolMessages(LEPUSDebuggerInfo *info) { (void)info; }
VOLTA_WEAK void HandleDebuggerException(LEPUSContext *ctx) { (void)ctx; }
VOLTA_WEAK void PushBackQueue(struct queue *q, const char *content) {
  (void)q; (void)content;
}
VOLTA_WEAK void SendPausedEvent(LEPUSDebuggerInfo *info, const uint8_t *cur_pc,
                                LEPUSValue bp_id, const char *reason) {
  (void)info; (void)cur_pc; (void)bp_id; (void)reason;
}
VOLTA_WEAK void *GetDebuggerInfoOpaque(LEPUSDebuggerInfo *info) {
  (void)info;
  return nullptr;
}
VOLTA_WEAK void SetDebuggerInfoOpaque(LEPUSDebuggerInfo *info, void *opaque) {
  (void)info; (void)opaque;
}
VOLTA_WEAK struct LEPUSDebuggerInfo *GetDebuggerInfo(LEPUSContext *ctx) {
  (void)ctx;
  return nullptr;
}
VOLTA_WEAK struct queue *GetDebuggerMessageQueue(struct LEPUSDebuggerInfo *info) {
  (void)info;
  return nullptr;
}
VOLTA_WEAK void SetDebuggerSourceCode(LEPUSContext *ctx, char *source_code) {
  (void)ctx; (void)source_code;
}
VOLTA_WEAK LEPUSScriptSource *AddDebuggerScript(LEPUSContext *ctx, char *script_source,
                                                char *filename, int32_t source_len,
                                                int32_t end_line_num) {
  (void)ctx; (void)script_source; (void)filename; (void)source_len; (void)end_line_num;
  return nullptr;
}
VOLTA_WEAK void InitDebuggerScript(LEPUSContext *ctx, LEPUSScriptSource *script) {
  (void)ctx; (void)script;
}
VOLTA_WEAK void PauseOnDebuggerKeyword(LEPUSDebuggerInfo *info, const uint8_t *cur_pc) {
  (void)info; (void)cur_pc;
}
VOLTA_WEAK uint8_t *GetFunctionDebugPC2LineBuf(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return nullptr;
}
VOLTA_WEAK const char *GetFunctionDebugFileName(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return nullptr;
}
VOLTA_WEAK uint32_t GetFunctionDebugId(struct LEPUSFunctionBytecode *b) {
  (void)b;
  return 0;
}
VOLTA_WEAK uint32_t DebuggerGetFuncSize(LEPUSContext *ctx) {
  (void)ctx;
  return 0;
}
VOLTA_WEAK void SetFunctionDebugPC2LineBufLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                              uint8_t *buf, int buf_len) {
  (void)ctx; (void)b; (void)buf; (void)buf_len;
}
VOLTA_WEAK void SetFunctionDebugFileName(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                         const char *filename, int len) {
  (void)ctx; (void)b; (void)filename; (void)len;
}
VOLTA_WEAK const char *GetFunctionName(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return nullptr;
}
VOLTA_WEAK int32_t GetFunctionDebugLineNum(LEPUSContext *ctx, struct LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return 0;
}
VOLTA_WEAK int GetFunctionDebugPC2LineLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return 0;
}
VOLTA_WEAK LEPUSFunctionBytecode **GetDebuggerAllFunction(LEPUSContext *ctx,
                                                          LEPUSValue top_level_function,
                                                          uint32_t *use_size) {
  (void)ctx; (void)top_level_function;
  if (use_size) *use_size = 0;
  return nullptr;
}
VOLTA_WEAK void SetFunctionDebugLineNum(LEPUSFunctionBytecode *b, int line_number) {
  (void)b; (void)line_number;
}
VOLTA_WEAK void SetFunctionDebugColumnNum(LEPUSFunctionBytecode *b, int64_t column_number) {
  (void)b; (void)column_number;
}
VOLTA_WEAK void SetDebuggerEndLineNum(LEPUSContext *ctx, int32_t end_line_num) {
  (void)ctx; (void)end_line_num;
}
VOLTA_WEAK void ComputeLineCol(int64_t line_col_num, int32_t *line, int64_t *column) {
  (void)line_col_num;
  if (line) *line = 0;
  if (column) *column = 0;
}
VOLTA_WEAK int GetFunctionBytecodeLen(LEPUSFunctionBytecode *b) {
  (void)b;
  return 0;
}
VOLTA_WEAK int32_t GetFunctionDebugSourceLen(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return 0;
}
VOLTA_WEAK int32_t GetFunctionDebugSourceOffset(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return 0;
}
VOLTA_WEAK const char *GetFunctionDebugSource(LEPUSContext *ctx, LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return nullptr;
}
VOLTA_WEAK void SetFunctionDebugSource(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                       const char *source, int32_t source_len) {
  (void)ctx; (void)b; (void)source; (void)source_len;
}
VOLTA_WEAK void SetFunctionDebugSourceOffset(LEPUSFunctionBytecode *b, int32_t source_offset) {
  (void)b; (void)source_offset;
}
VOLTA_WEAK void SetFunctionScript(LEPUSFunctionBytecode *b, LEPUSScriptSource *script) {
  (void)b; (void)script;
}
VOLTA_WEAK int64_t GetFunctionDebugColumnNum(LEPUSContext *ctx, struct LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return 0;
}
VOLTA_WEAK uint32_t GetFunctionVarDefCount(LEPUSFunctionBytecode *b) {
  (void)b;
  return 0;
}
VOLTA_WEAK const char *GetFunctionVarDefName(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                             uint32_t idx) {
  (void)ctx; (void)b; (void)idx;
  return nullptr;
}
VOLTA_WEAK int32_t GetFunctionVarDefScopeLevel(LEPUSFunctionBytecode *b, uint32_t idx) {
  (void)b; (void)idx;
  return 0;
}
VOLTA_WEAK int32_t GetFunctionVarDefScopeNext(LEPUSFunctionBytecode *b, uint32_t idx) {
  (void)b; (void)idx;
  return 0;
}
VOLTA_WEAK uint8_t GetFunctionVarDefFlags(LEPUSFunctionBytecode *b, uint32_t idx) {
  (void)b; (void)idx;
  return 0;
}
VOLTA_WEAK void SetFunctionVarDefs(LEPUSContext *ctx, LEPUSFunctionBytecode *b,
                                   const char **var_names, const int32_t *scope_levels,
                                   const int32_t *scope_next_info, const uint8_t *flags,
                                   uint32_t count) {
  (void)ctx; (void)b; (void)var_names; (void)scope_levels;
  (void)scope_next_info; (void)flags; (void)count;
}
VOLTA_WEAK void ProcessProtocolMessagesWithViewID(LEPUSDebuggerInfo *info, int32_t view_id) {
  (void)info; (void)view_id;
}
VOLTA_WEAK void SendScriptParsedNotificationWithViewID(LEPUSContext *ctx,
                                                       LEPUSScriptSource *source,
                                                       int32_t view_id) {
  (void)ctx; (void)source; (void)view_id;
}
VOLTA_WEAK void SendScriptFailToParseNotificationWithViewID(LEPUSContext *ctx,
                                                            LEPUSScriptSource *script,
                                                            int32_t view_id) {
  (void)ctx; (void)script; (void)view_id;
}
VOLTA_WEAK void DeleteScriptByURL(LEPUSContext *ctx, const char *filename) {
  (void)ctx; (void)filename;
}
VOLTA_WEAK void DeleteConsoleMessageWithURL(LEPUSContext *ctx, const char *url) {
  (void)ctx; (void)url;
}
VOLTA_WEAK int32_t GetExecutionContextId(LEPUSContext *ctx) {
  (void)ctx;
  return 0;
}
VOLTA_WEAK void SetContextConsoleInspect(LEPUSContext *ctx, bool enabled) {
  (void)ctx; (void)enabled;
}
VOLTA_WEAK const char *GetConsoleObject(LEPUSContext *ctx, const char *obj) {
  (void)ctx; (void)obj;
  return nullptr;
}
VOLTA_WEAK int64_t *GetFunctionLineNums(LEPUSContext *ctx, const LEPUSFunctionBytecode *b,
                                        size_t *len) {
  (void)ctx; (void)b;
  if (len) *len = 0;
  return nullptr;
}
VOLTA_WEAK void SetCpuProfilerInterval(LEPUSContext *ctx, int32_t interval) {
  (void)ctx; (void)interval;
}
VOLTA_WEAK void StartCpuProfiler(LEPUSContext *ctx) { (void)ctx; }
VOLTA_WEAK LEPUSValue StopCpuProfiler(LEPUSContext *ctx) {
  (void)ctx;
  return LEPUS_UNDEFINED;
}
VOLTA_WEAK LEPUSValue GetFunctionCallerString(LEPUSContext *ctx, const LEPUSFunctionBytecode *b) {
  (void)ctx; (void)b;
  return LEPUS_UNDEFINED;
}
VOLTA_WEAK void SetJSDebuggerName(LEPUSContext *ctx, const char *name) {
  (void)ctx; (void)name;
}
VOLTA_WEAK void RegisterQJSDebuggerCallbacks(LEPUSRuntime *rt, void **funcs,
                                             int32_t callback_size) {
  (void)rt; (void)funcs; (void)callback_size;
}
VOLTA_WEAK void PrepareQJSDebuggerDefer(LEPUSContext *ctx, void **funcs,
                                        int32_t callback_size) {
  (void)ctx; (void)funcs; (void)callback_size;
}
VOLTA_WEAK void PrepareQJSDebuggerForSharedContext(LEPUSContext *ctx, void **funcs,
                                                   int32_t callback_size,
                                                   bool devtool_connect) {
  (void)ctx; (void)funcs; (void)callback_size; (void)devtool_connect;
}
}
"""


def run(command, *, cwd=None, env=None, capture_output=False):
    cmd = [str(part) for part in command]
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(
        cmd,
        cwd=cwd,
        env=env,
        check=True,
        text=True,
        capture_output=capture_output,
    )


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def ensure_framework_executable_metadata(framework: Path, staging_dir: Path) -> Path:
    info_plist = framework / "Info.plist"
    with info_plist.open("rb") as fh:
        info = plistlib.load(fh)
    executable = info.get("CFBundleExecutable", framework.stem)
    binary = framework / executable
    if not binary.is_file():
        raise FileNotFoundError(f"Missing framework binary: {binary}")
    if "CFBundleExecutable" in info:
        return framework
    dest = staging_dir / framework.name
    if dest.exists():
        shutil.rmtree(dest)
    shutil.copytree(framework, dest, symlinks=False)
    info["CFBundleExecutable"] = executable
    with (dest / "Info.plist").open("wb") as fh:
        plistlib.dump(info, fh)
    return dest


def find_built_framework(products_dir: Path, name: str) -> Path:
    candidates = [
        p
        for p in products_dir.rglob(f"{name}.framework")
        if p.is_dir() and "XCFrameworkIntermediates" not in p.parts
    ]
    if not candidates:
        raise FileNotFoundError(
            f"Could not find {name}.framework under {products_dir}"
        )
    return min(candidates, key=lambda p: (len(p.parts), str(p)))


def find_built_bundle(products_dir: Path, name: str) -> Path:
    candidates = [
        p
        for p in products_dir.rglob(f"{name}.bundle")
        if p.is_dir() and "XCFrameworkIntermediates" not in p.parts
    ]
    if not candidates:
        raise FileNotFoundError(
            f"Could not find {name}.bundle under {products_dir}"
        )
    return min(candidates, key=lambda p: (len(p.parts), str(p)))


def detect_podspec_version(lynx_root: Path) -> str:
    podspec = lynx_root / "Lynx.podspec"
    if podspec.is_file():
        text = podspec.read_text(encoding="utf-8")
        match = re.search(r"s\.version\s*=\s*['\"]([^'\"]+)['\"]", text)
        if match:
            return match.group(1)
    return "0.0.1"


def copy_ssziparchive_zlib_headers(lynx_root: Path, host_dir: Path) -> None:
    destination = host_dir / "Pods" / "SSZipArchive" / "SSZipArchive" / "minizip"
    if not destination.is_dir():
        return
    source_dir = lynx_root / "third_party" / "zlib"
    for name in ("zlib.h", "zconf.h"):
        source = source_dir / name
        if not source.is_file():
            raise FileNotFoundError(f"Vendored zlib header does not exist: {source}")
        shutil.copy2(source, destination / name)


def create_lynx_service_devtool_local_pod(host_dir: Path, lynx_root: Path) -> Path:
    pod_dir = host_dir / "LocalPods" / "LynxServiceDevtool"
    if pod_dir.exists():
        shutil.rmtree(pod_dir)
    include_dir = pod_dir / "Include" / "LynxService"
    src_dir = pod_dir / "Sources"
    include_dir.mkdir(parents=True)
    src_dir.mkdir(parents=True)

    devtool_service_dir = lynx_root / "platform/darwin/ios/lynx_service/devtool"
    hdr_src = devtool_service_dir / "LynxDevToolService.h"
    mm_src = devtool_service_dir / "LynxDevToolService.mm"
    if not hdr_src.is_file() or not mm_src.is_file():
        raise FileNotFoundError(f"Missing LynxDevToolService sources under {devtool_service_dir}")

    shutil.copy2(hdr_src, include_dir / "LynxDevToolService.h")
    shutil.copy2(mm_src, src_dir / "LynxDevToolService.mm")

    pod_version = detect_podspec_version(lynx_root)
    (pod_dir / "LynxServiceDevtool.podspec").write_text(
        f"""Pod::Spec.new do |s|
  s.name             = 'LynxServiceDevtool'
  s.version          = {json.dumps(pod_version)}
  s.summary          = 'Volta LynxServiceDevtool iOS static framework.'
  s.homepage         = 'https://github.com/suisanka/lynx'
  s.license          = 'Apache 2.0'
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :path => '.' }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.requires_arc          = true
  s.source_files          = ['Include/LynxService/LynxDevToolService.h', 'Sources/LynxDevToolService.mm']
  s.public_header_files   = 'Include/LynxService/LynxDevToolService.h'
  s.header_mappings_dir   = 'Include'
  s.compiler_flags        = ['-Wall', '-Wextra', '-Wno-unused-parameter', '-fno-rtti']
  s.pod_target_xcconfig   = {{
    'GCC_PREPROCESSOR_DEFINITIONS' => 'OS_IOS=1 ENABLE_TRACE_PERFETTO=0 NDEBUG=1',
    'CLANG_CXX_LANGUAGE_STANDARD'  => 'gnu++17',
    'OTHER_CPLUSPLUSFLAGS'         => '-fno-aligned-allocation -fno-c++-static-destructors',
    'HEADER_SEARCH_PATHS'          => '"$(PODS_TARGET_SRCROOT)/Include" "${{PODS_ROOT}}/Lynx" "${{PODS_ROOT}}/Lynx/lynx" "${{PODS_ROOT}}/LynxBase" "${{PODS_ROOT}}/LynxBase/lynx" "${{PODS_ROOT}}/LynxServiceAPI" "${{PODS_ROOT}}/LynxServiceAPI/lynx"',
  }}
  s.dependency 'Lynx/Framework'
  s.dependency 'LynxDevtool/Framework'
  s.dependency 'LynxServiceAPI/Core'
  s.libraries             = ['c++']
end
""",
        encoding="utf-8",
    )
    return pod_dir


def build_and_attach_qjs_inspector_weak_stubs(
    lynx_root: Path,
    primjs_root: Path,
    work_dir: Path,
    sdk: str,
    arch: str,
    framework_binary: Path,
) -> None:
    sdk_path = run(
        ["xcrun", "--sdk", sdk, "--show-sdk-path"], capture_output=True
    ).stdout.strip()
    min_flag = (
        f"-miphoneos-version-min={IOS_BUILD_DEPLOYMENT_TARGET}"
        if sdk == "iphoneos"
        else f"-mios-simulator-version-min={IOS_BUILD_DEPLOYMENT_TARGET}"
    )
    stub_src = work_dir / "volta_qjs_inspector_weak_stubs.cc"
    stub_obj = work_dir / f"volta_qjs_inspector_weak_stubs-{sdk}-{arch}.o"
    stub_src.write_text(VOLTA_QJS_INSPECTOR_WEAK_STUBS_CC, encoding="utf-8")
    run(
        [
            "xcrun",
            "--sdk",
            sdk,
            "clang++",
            "-std=gnu++17",
            "-Os",
            "-c",
            "-arch",
            arch,
            "-isysroot",
            sdk_path,
            min_flag,
            "-DOS_IOS=1",
            "-DENABLE_LEPUSNG",
            "-DLYNX_SIMPLIFY=0",
            "-I",
            str(primjs_root / "src" / "interpreter"),
            "-I",
            str(primjs_root / "src" / "interpreter" / "quickjs" / "include"),
            "-I",
            str(lynx_root),
            "-I",
            str(lynx_root / "third_party"),
            "-I",
            str(lynx_root / "third_party" / "quickjs" / "include"),
            str(stub_src),
            "-o",
            str(stub_obj),
        ]
    )
    merged_bin = work_dir / f"{framework_binary.name}-merged-{sdk}-{arch}"
    run(["libtool", "-static", "-o", str(merged_bin), str(framework_binary), str(stub_obj)])
    framework_binary.unlink()
    shutil.move(merged_bin, framework_binary)


def create_xcode_host_project(
    work_dir: Path,
    lynx_root: Path,
    project_name: str,
    deployment_target: str,
    source_files: dict[str, str],
    swift_version: str | None = None,
) -> None:
    sources_dir = work_dir / "Sources"
    sources_dir.mkdir(parents=True, exist_ok=True)
    rel_files = []
    for filename, content in source_files.items():
        file_path = sources_dir / filename
        file_path.parent.mkdir(parents=True, exist_ok=True)
        file_path.write_text(content, encoding="utf-8")
        rel_files.append(f"Sources/{filename}")

    files_ruby = ", ".join(json.dumps(f) for f in rel_files)
    swift_setting = (
        f"  config.build_settings['SWIFT_VERSION'] = {json.dumps(swift_version)}\n"
        if swift_version
        else ""
    )
    script = work_dir / "create_project.rb"
    script.write_text(
        "require 'xcodeproj'\n"
        f"project = Xcodeproj::Project.new({json.dumps(project_name + '.xcodeproj')})\n"
        f"target = project.new_target(:application, {json.dumps(project_name)}, :ios, {json.dumps(deployment_target)})\n"
        "group = project.main_group.new_group('Sources')\n"
        f"refs = [{files_ruby}].map {{ |path| group.new_file(path) }}\n"
        "target.add_file_references(refs)\n"
        "target.build_configurations.each do |config|\n"
        "  config.build_settings['CODE_SIGNING_ALLOWED'] = 'NO'\n"
        "  config.build_settings['GENERATE_INFOPLIST_FILE'] = 'YES'\n"
        "  config.build_settings['ENABLE_BITCODE'] = 'NO'\n"
        f"{swift_setting}"
        "end\n"
        "project.save\n",
        encoding="utf-8",
    )
    env = os.environ.copy()
    env["BUNDLE_GEMFILE"] = str(lynx_root / "Gemfile")
    run(["bundle", "exec", "ruby", script.name], cwd=work_dir, env=env)


def create_source_build_podfile(
    work_dir: Path,
    lynx_root: Path,
    primjs_root: Path,
    *,
    with_devtool: bool = False,
    lynx_service_devtool_pod: Path | None = None,
) -> None:
    lynx_q = json.dumps(str(lynx_root))
    primjs_q = json.dumps(str(primjs_root))
    devtool_sources = "source 'https://cdn.cocoapods.org/'\n" if with_devtool else ""
    devtool_pods = ""
    if with_devtool:
        if lynx_service_devtool_pod is None:
            raise ValueError("lynx_service_devtool_pod is required when with_devtool=True")
        svc_devtool_q = json.dumps(str(lynx_service_devtool_pod))
        devtool_pods = f"""  pod 'BaseDevtool', :path => {lynx_q}
  pod 'LynxDevtool/Framework', :path => {lynx_q}
  pod 'LynxDevtool/LynxCore', :path => {lynx_q}
  pod 'LynxServiceDevtool', :path => {svc_devtool_q}
  pod 'PrimJS/quickjs_debugger', :path => {primjs_q}
  pod 'PrimJS/quickjs_heapprofiler', :path => {primjs_q}
  pod 'PrimJS/quickjs_profiler', :path => {primjs_q}
"""
    podfile = f"""{devtool_sources}platform :ios, '{IOS_BUILD_DEPLOYMENT_TARGET}'
use_frameworks! :linkage => :static
project 'VoltaLynxBuildHost.xcodeproj'

target 'VoltaLynxBuildHost' do
  pod 'LynxServiceAPI/Core', :path => {lynx_q}
  pod 'LynxServiceAPI/Native', :path => {lynx_q}
  pod 'LynxBase/Framework', :path => {lynx_q}
  pod 'Lynx/Framework', :path => {lynx_q}
  pod 'Lynx/ReleaseResource', :path => {lynx_q}
{devtool_pods}  pod 'PrimJS/quickjs', :path => {primjs_q}
  pod 'PrimJS/napi/env', :path => {primjs_q}
  pod 'PrimJS/napi/quickjs', :path => {primjs_q}
  pod 'PrimJS/napi/jsc', :path => {primjs_q}
end

post_install do |installer|
  installer.pods_project.targets.each do |target|
    target.build_configurations.each do |config|
      config.build_settings['BUILD_LIBRARY_FOR_DISTRIBUTION'] = 'YES'
      config.build_settings['CODE_SIGNING_ALLOWED'] = 'NO'
      config.build_settings['ENABLE_BITCODE'] = 'NO'
      config.build_settings['GCC_GENERATE_DEBUGGING_SYMBOLS'] = 'NO'
      config.build_settings['IPHONEOS_DEPLOYMENT_TARGET'] = '{IOS_BUILD_DEPLOYMENT_TARGET}'
      config.build_settings['GCC_TREAT_WARNINGS_AS_ERRORS'] = 'NO'
      config.build_settings['GCC_WARN_ABOUT_DEPRECATED_FUNCTIONS'] = 'NO'
      config.build_settings['WARNING_CFLAGS'] = ['$(inherited)', '-Wno-deprecated-declarations', '-Wno-deprecated-implementations']
      if target.name == 'SSZipArchive'
        defs = config.build_settings['GCC_PREPROCESSOR_DEFINITIONS'] || ['$(inherited)']
        defs = [defs] unless defs.is_a?(Array)
        config.build_settings['GCC_PREPROCESSOR_DEFINITIONS'] = defs + ['CHROMIUM_ZLIB_NO_CHROMECONF=1']
      end
      if %w[Lynx PrimJS BaseDevtool LynxDevtool LynxServiceDevtool].include?(target.name)
        extra_headers = [
          {json.dumps(str(primjs_root))},
          {json.dumps(str(primjs_root / "src"))},
          {json.dumps(str(primjs_root / "src/interpreter"))},
          {json.dumps(str(primjs_root / "src/gc"))},
          {json.dumps(str(primjs_root / "src/interpreter/quickjs/include"))},
          {json.dumps(str(primjs_root / "src/napi"))},
          {json.dumps(str(primjs_root / "src/napi/env"))},
          {json.dumps(str(primjs_root / "src/napi/quickjs"))},
          {json.dumps(str(primjs_root / "src/napi/jsc"))},
        ]
        existing = config.build_settings['HEADER_SEARCH_PATHS'] || '$(inherited)'
        existing = [existing] unless existing.is_a?(Array)
        config.build_settings['HEADER_SEARCH_PATHS'] = existing + extra_headers.map {{ |p| "\\\"#{{p}}\\\"" }}
      end
    end
    if target.respond_to?(:source_build_phase) && target.source_build_phase
      target.source_build_phase.files.each do |file|
        next unless file.settings && file.settings['COMPILER_FLAGS']
        file.settings['COMPILER_FLAGS'] = file.settings['COMPILER_FLAGS'].gsub(/(?:^|\\s)-Werror(?=\\s|$)/, ' ')
      end
    end
  end
end
"""
    (work_dir / "Podfile").write_text(podfile, encoding="utf-8")


def verify_binary_volta_symbols(binary: Path, arch: str, label: str) -> list[str]:
    proc = run(["nm", "-arch", arch, "-gU", str(binary)], capture_output=True)
    defined_global = set()
    for line in proc.stdout.splitlines():
        match = re.search(r"\b([A-Z])\s+(_volta_\w+)$", line.strip())
        if match and match.group(1) == "T":
            defined_global.add(match.group(2))
    missing = [s for s in REQUIRED_VOLTA_SYMBOLS if s not in defined_global]
    print(f"nm -arch {arch} -gU {label}: found {sorted(defined_global)}", flush=True)
    if missing:
        raise RuntimeError(
            f"Missing globally exported Volta C ABI symbols in {label} ({arch}): {missing}"
        )
    return sorted(defined_global)


def cmd_build_slice(args) -> int:
    lynx_root = args.lynx_root.resolve()
    primjs_root = args.primjs_root.resolve()
    work_dir = args.work_dir.resolve()
    output_tar = args.output_tar.resolve()

    host_dir = work_dir / "xcode-host"
    if host_dir.exists():
        shutil.rmtree(host_dir)
    host_dir.mkdir(parents=True)

    create_xcode_host_project(
        host_dir,
        lynx_root,
        "VoltaLynxBuildHost",
        IOS_BUILD_DEPLOYMENT_TARGET,
        {
            "main.m": "#import <UIKit/UIKit.h>\nint main(int argc, char **argv) { return 0; }\n"
        },
    )
    svc_devtool_pod = None
    if args.with_devtool:
        svc_devtool_pod = create_lynx_service_devtool_local_pod(work_dir, lynx_root)
    create_source_build_podfile(
        host_dir,
        lynx_root,
        primjs_root,
        with_devtool=args.with_devtool,
        lynx_service_devtool_pod=svc_devtool_pod,
    )

    env = os.environ.copy()
    env["PACKAGE_ENV"] = "prod"
    env.setdefault("POD_VERSION", "4.5.0-volta-4.5-m6-es2022")
    env["LANG"] = "en_US.UTF-8"
    run(
        ["bundle", "exec", "pod", "install", f"--project-directory={host_dir}"],
        cwd=lynx_root,
        env=env,
    )
    if args.with_devtool:
        copy_ssziparchive_zlib_headers(lynx_root, host_dir)

    derived_data = host_dir / f"DerivedData-{args.sdk}-{args.arch}"
    run(
        [
            "xcodebuild",
            "-workspace",
            str(host_dir / "VoltaLynxBuildHost.xcworkspace"),
            "-scheme",
            "VoltaLynxBuildHost",
            "-configuration",
            "Release",
            "-sdk",
            args.sdk,
            "-derivedDataPath",
            str(derived_data),
            "CODE_SIGNING_ALLOWED=NO",
            "ONLY_ACTIVE_ARCH=NO",
            f"ARCHS={args.arch}",
            "build",
        ]
    )
    products_dir = derived_data / "Build" / "Products" / f"Release-{args.sdk}"

    slice_stage = work_dir / f"slice-{args.sdk}-{args.arch}"
    if slice_stage.exists():
        shutil.rmtree(slice_stage)
    slice_stage.mkdir(parents=True)

    frameworks_to_collect = FRAMEWORKS + (DEVTOOL_FRAMEWORKS if args.with_devtool else ())
    for fw_name in frameworks_to_collect:
        built_fw = find_built_framework(products_dir, fw_name)
        prepped = ensure_framework_executable_metadata(
            built_fw, work_dir / "meta-staging" / fw_name
        )
        dst_fw = slice_stage / f"{fw_name}.framework"
        shutil.copytree(prepped, dst_fw, symlinks=True)
        if fw_name == "LynxDevtool":
            build_and_attach_qjs_inspector_weak_stubs(
                lynx_root,
                primjs_root,
                work_dir,
                args.sdk,
                args.arch,
                dst_fw / fw_name,
            )
        run(["strip", "-S", str(dst_fw / fw_name)])

    if args.with_devtool:
        bundles_dir = slice_stage / "bundles"
        bundles_dir.mkdir(parents=True, exist_ok=True)
        for bundle_name in DEVTOOL_BUNDLES:
            built_bundle = find_built_bundle(products_dir, bundle_name)
            shutil.copytree(
                built_bundle,
                bundles_dir / f"{bundle_name}.bundle",
                symlinks=True,
            )

    verify_binary_volta_symbols(
        slice_stage / "Lynx.framework" / "Lynx",
        args.arch,
        f"{args.sdk}-{args.arch}/Lynx.framework/Lynx",
    )

    lynx_core_js = lynx_root / "platform/darwin/ios/JSAssets/release/lynx_core.js"
    if lynx_core_js.is_file():
        shutil.copy2(lynx_core_js, slice_stage / "lynx_core.js")

    output_tar.parent.mkdir(parents=True, exist_ok=True)
    run(["tar", "-czf", str(output_tar), "-C", str(slice_stage), "."])
    print(f"Created slice archive {output_tar} ({output_tar.stat().st_size} bytes)", flush=True)
    return 0


def merge_simulator_framework(arm64_fw: Path, x86_64_fw: Path, out_fw: Path) -> None:
    if out_fw.exists():
        shutil.rmtree(out_fw)
    shutil.copytree(arm64_fw, out_fw, symlinks=True)

    fw_name = arm64_fw.stem
    arm64_bin = arm64_fw / fw_name
    x86_64_bin = x86_64_fw / fw_name
    out_bin = out_fw / fw_name
    out_bin.unlink()
    run(["lipo", "-create", str(arm64_bin), str(x86_64_bin), "-output", str(out_bin)])

    # Merge any architecture-specific Swift module files if present.
    x86_swiftmodule = x86_64_fw / "Modules" / f"{fw_name}.swiftmodule"
    out_swiftmodule = out_fw / "Modules" / f"{fw_name}.swiftmodule"
    if x86_swiftmodule.is_dir() and out_swiftmodule.is_dir():
        for item in x86_swiftmodule.iterdir():
            dest = out_swiftmodule / item.name
            if not dest.exists():
                if item.is_dir():
                    shutil.copytree(item, dest, symlinks=True)
                else:
                    shutil.copy2(item, dest)


def verify_xcframework_volta_symbols(lynx_xcframework: Path) -> dict:
    with (lynx_xcframework / "Info.plist").open("rb") as fh:
        plist = plistlib.load(fh)

    report = {}
    seen_device = False
    seen_sim = False

    for lib in plist.get("AvailableLibraries", []):
        lib_id = lib["LibraryIdentifier"]
        lib_path = lib["LibraryPath"]
        variant = lib.get("SupportedPlatformVariant", "")
        archs = lib.get("SupportedArchitectures", [])
        fw_dir = lynx_xcframework / lib_id / lib_path
        binary = fw_dir / fw_dir.stem
        if not binary.is_file():
            raise FileNotFoundError(f"Missing Lynx framework binary: {binary}")

        if variant == "":
            seen_device = True
        elif variant == "simulator":
            seen_sim = True

        for arch in archs:
            found = verify_binary_volta_symbols(
                binary, arch, str(binary.relative_to(lynx_xcframework))
            )
            report[f"{lib_id}:{arch}"] = found

    if not seen_device or not seen_sim:
        raise RuntimeError(
            f"Expected both device and simulator slices in {lynx_xcframework} "
            f"(device={seen_device}, simulator={seen_sim})"
        )
    return report


def write_prebuilt_podspecs(
    stage_dir: Path,
    version: str,
    repository: str,
    release_tag: str,
    zip_name: str,
    *,
    with_devtool: bool = False,
) -> list[str]:
    http_url = (
        f"https://github.com/{repository}/releases/download/{release_tag}/{zip_name}"
    )

    lynx_service_api = f"""Pod::Spec.new do |s|
  s.name             = 'LynxServiceAPI'
  s.version          = {json.dumps(version)}
  s.summary          = 'Prebuilt Volta LynxServiceAPI iOS XCFramework.'
  s.homepage         = 'https://github.com/{repository}'
  s.license          = {{ :type => 'Apache-2.0', :text => 'Licensed under the Apache License, Version 2.0.' }}
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :http => {json.dumps(http_url)} }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.default_subspec       = 'Core'

  s.subspec 'Core' do |core|
    core.vendored_frameworks = 'LynxServiceAPI/Frameworks/LynxServiceAPI.xcframework'
    core.libraries           = ['c++']
  end

  s.subspec 'Native' do |native|
    native.dependency 'LynxServiceAPI/Core'
  end
end
"""

    lynx_base = f"""Pod::Spec.new do |s|
  s.name             = 'LynxBase'
  s.version          = {json.dumps(version)}
  s.summary          = 'Prebuilt Volta LynxBase iOS XCFramework.'
  s.homepage         = 'https://github.com/{repository}'
  s.license          = {{ :type => 'Apache-2.0', :text => 'Licensed under the Apache License, Version 2.0.' }}
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :http => {json.dumps(http_url)} }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.default_subspec       = 'Framework'

  s.subspec 'Framework' do |fw|
    fw.vendored_frameworks = 'LynxBase/Frameworks/LynxBase.xcframework'
    fw.dependency 'LynxServiceAPI/Core', s.version.to_s
    fw.libraries           = ['c++']
  end
end
"""

    lynx = f"""Pod::Spec.new do |s|
  s.name             = 'Lynx'
  s.version          = {json.dumps(version)}
  s.summary          = 'Prebuilt Volta Lynx iOS XCFramework with native __volta Spark Ops.'
  s.homepage         = 'https://github.com/{repository}'
  s.license          = {{ :type => 'Apache-2.0', :text => 'Licensed under the Apache License, Version 2.0.' }}
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :http => {json.dumps(http_url)} }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.default_subspec       = 'Framework'
  s.preserve_paths        = ['Lynx/Headers/volta_spark_ops.h']

  s.subspec 'ReleaseResource' do |rr|
    rr.resource_bundles = {{ 'LynxResources' => ['Lynx/Resources/lynx_core.js'] }}
  end

  s.subspec 'Framework' do |fw|
    fw.vendored_frameworks = 'Lynx/Frameworks/Lynx.xcframework'
    fw.dependency 'Lynx/ReleaseResource'
    fw.dependency 'LynxBase/Framework', s.version.to_s
    fw.dependency 'PrimJS/quickjs'
    fw.dependency 'PrimJS/napi/env'
    fw.dependency 'PrimJS/napi/quickjs'
    fw.dependency 'PrimJS/napi/jsc'
    fw.frameworks = [
      'Accelerate',
      'AudioToolbox',
      'CoreGraphics',
      'CoreImage',
      'CoreText',
      'JavaScriptCore',
      'NaturalLanguage',
      'QuartzCore',
      'UIKit',
      'WebKit',
    ]
    fw.libraries = ['c++']
  end

  s.subspec 'Air' do |air|
    air.dependency 'Lynx/Framework'
  end
end
"""

    (stage_dir / "LynxServiceAPI.podspec").write_text(
        lynx_service_api, encoding="utf-8"
    )
    (stage_dir / "LynxBase.podspec").write_text(lynx_base, encoding="utf-8")
    (stage_dir / "Lynx.podspec").write_text(lynx, encoding="utf-8")
    written = ["Lynx.podspec", "LynxBase.podspec", "LynxServiceAPI.podspec"]

    if with_devtool:
        # Bundle BaseDevtool.xcframework inside LynxDevtool.podspec (without placing
        # BaseDevtool.podspec or LynxService.podspec at the flat root) so Spark
        # Debug-only Podfile isolation keeps 0 DevTool pods in Release builds.
        lynx_devtool = f"""Pod::Spec.new do |s|
  s.name             = 'LynxDevtool'
  s.version          = {json.dumps(version)}
  s.summary          = 'Prebuilt Volta LynxDevtool and BaseDevtool iOS XCFrameworks.'
  s.homepage         = 'https://github.com/{repository}'
  s.license          = {{ :type => 'Apache-2.0', :text => 'Licensed under the Apache License, Version 2.0.' }}
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :http => {json.dumps(http_url)} }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.default_subspec       = 'Framework'

  s.subspec 'Framework' do |fw|
    fw.vendored_frameworks = [
      'LynxDevtool/Frameworks/LynxDevtool.xcframework',
      'LynxDevtool/Frameworks/BaseDevtool.xcframework',
    ]
    fw.resources = [
      'LynxDevtool/Resources/LynxDebugResources.bundle',
      'LynxDevtool/Resources/LynxBaseDevToolResources.bundle',
    ]
    fw.dependency 'Lynx/Framework', s.version.to_s
    fw.dependency 'LynxBase/Framework', s.version.to_s
    fw.dependency 'LynxServiceAPI/Core', s.version.to_s
    fw.dependency 'PrimJS'
    fw.dependency 'DebugRouter', '>= 5.0.18'
    fw.dependency 'SocketRocket'
    fw.frameworks = ['CoreTelephony', 'IOKit', 'SystemConfiguration', 'UIKit', 'WebKit']
    fw.libraries  = ['c++', 'stdc++']
  end
end
"""
        lynx_service_devtool = f"""Pod::Spec.new do |s|
  s.name             = 'LynxServiceDevtool'
  s.version          = {json.dumps(version)}
  s.summary          = 'Prebuilt Volta LynxServiceDevtool iOS XCFramework.'
  s.homepage         = 'https://github.com/{repository}'
  s.license          = {{ :type => 'Apache-2.0', :text => 'Licensed under the Apache License, Version 2.0.' }}
  s.author           = 'Volta / Lynx Authors'
  s.source           = {{ :http => {json.dumps(http_url)} }}

  s.ios.deployment_target = '{IOS_BUILD_DEPLOYMENT_TARGET}'
  s.static_framework      = true
  s.vendored_frameworks   = 'LynxServiceDevtool/Frameworks/LynxServiceDevtool.xcframework'
  s.dependency              'Lynx/Framework', s.version.to_s
  s.dependency              'LynxDevtool', s.version.to_s
  s.dependency              'LynxServiceAPI/Core', s.version.to_s
  s.libraries             = ['c++']
end
"""
        (stage_dir / "LynxDevtool.podspec").write_text(lynx_devtool, encoding="utf-8")
        (stage_dir / "LynxServiceDevtool.podspec").write_text(
            lynx_service_devtool, encoding="utf-8"
        )
        written.extend(["LynxDevtool.podspec", "LynxServiceDevtool.podspec"])

    return written


def smoke_test_prebuilt_zip(
    lynx_root: Path,
    zip_path: Path,
    smoke_dir: Path,
    primjs_zip: Path | None = None,
    primjs_root: Path | None = None,
    *,
    with_devtool: bool = False,
) -> None:
    if smoke_dir.exists():
        shutil.rmtree(smoke_dir)
    pods_dir = smoke_dir / "ios-pods"
    app_dir = smoke_dir / "app"
    pods_dir.mkdir(parents=True)
    app_dir.mkdir(parents=True)

    run(["unzip", "-oq", str(zip_path), "-d", str(pods_dir)])
    if primjs_zip is not None:
        # Extract PrimJS into the exact same flat-root directory to prove zero collisions!
        run(["unzip", "-oq", str(primjs_zip), "-d", str(pods_dir)])
        primjs_pod_dir = pods_dir
    elif primjs_root is not None:
        primjs_pod_dir = primjs_root
    else:
        raise ValueError("Either --primjs-zip or --primjs-root is required for smoke test")

    create_xcode_host_project(
        app_dir,
        lynx_root,
        "VoltaPrebuiltSmoke",
        "17.0",
        {
            "SmokeApp.swift": (
                "import UIKit\n"
                "import Lynx\n"
                "@_silgen_name(\"volta_smoke_link_check\")\n"
                "func volta_smoke_link_check() -> Int32\n"
                "@main\n"
                "final class SmokeAppDelegate: UIResponder, UIApplicationDelegate {\n"
                "  func application(\n"
                "    _ application: UIApplication,\n"
                "    didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil\n"
                "  ) -> Bool {\n"
                "    _ = LynxView.self\n"
                "    return volta_smoke_link_check() >= 0\n"
                "  }\n"
                "}\n"
            ),
            "SmokeVoltaOps.c": (
                "#include <stdint.h>\n"
                "extern void volta_set_host_vtable(const void* vtable);\n"
                "extern int32_t volta_emit_stream_event(int32_t id, int32_t code, const void* payload, uint32_t argc);\n"
                "extern void volta_complete_async(void* ctx, int32_t status, const void* val);\n"
                "__attribute__((used)) int32_t volta_smoke_link_check(void) {\n"
                "  volta_set_host_vtable(0);\n"
                "  volta_complete_async(0, 0, 0);\n"
                "  return volta_emit_stream_event(0, 0, 0, 0);\n"
                "}\n"
            ),
        },
        swift_version="6.0",
    )

    pods_q = json.dumps(str(pods_dir))
    primjs_q = json.dumps(str(primjs_pod_dir))
    (app_dir / "Podfile").write_text(
        f"""platform :ios, '17.0'
use_frameworks! :linkage => :static
project 'VoltaPrebuiltSmoke.xcodeproj'

target 'VoltaPrebuiltSmoke' do
  pod 'Lynx/Framework', :path => {pods_q}
  pod 'LynxBase', :path => {pods_q}
  pod 'LynxServiceAPI', :path => {pods_q}
  pod 'PrimJS', :path => {primjs_q}
end

post_install do |installer|
  installer.pods_project.targets.each do |target|
    target.build_configurations.each do |config|
      config.build_settings['IPHONEOS_DEPLOYMENT_TARGET'] = '17.0'
      config.build_settings['CODE_SIGNING_ALLOWED'] = 'NO'
      config.build_settings['GCC_TREAT_WARNINGS_AS_ERRORS'] = 'NO'
    end
  end
end
""",
        encoding="utf-8",
    )

    env = os.environ.copy()
    env["BUNDLE_GEMFILE"] = str(lynx_root / "Gemfile")
    env.setdefault("POD_VERSION", "4.5.0-volta-4.5-m6-es2022")
    env["LANG"] = "en_US.UTF-8"
    run(
        ["bundle", "exec", "pod", "install", f"--project-directory={app_dir}"],
        cwd=lynx_root,
        env=env,
    )

    for sdk, arch in (("iphonesimulator", "arm64"), ("iphonesimulator", "x86_64"), ("iphoneos", "arm64")):
        run(
            [
                "xcodebuild",
                "-workspace",
                str(app_dir / "VoltaPrebuiltSmoke.xcworkspace"),
                "-scheme",
                "VoltaPrebuiltSmoke",
                "-configuration",
                "Release",
                "-sdk",
                sdk,
                "-derivedDataPath",
                str(smoke_dir / f"DerivedData-{sdk}-{arch}"),
                "CODE_SIGNING_ALLOWED=NO",
                f"ARCHS={arch}",
                "build",
            ]
        )

    if with_devtool:
        dev_app_dir = smoke_dir / "app-devtool"
        dev_app_dir.mkdir(parents=True)
        create_xcode_host_project(
            dev_app_dir,
            lynx_root,
            "VoltaPrebuiltSmokeDevtool",
            "17.0",
            {
                "SmokeDevtoolApp.swift": (
                    "import UIKit\n"
                    "import Lynx\n"
                    "import LynxDevtool\n"
                    "@_silgen_name(\"volta_smoke_link_check\")\n"
                    "func volta_smoke_link_check() -> Int32\n"
                    "@_silgen_name(\"volta_smoke_devtool_service_check\")\n"
                    "func volta_smoke_devtool_service_check() -> Int32\n"
                    "@main\n"
                    "final class SmokeDevtoolAppDelegate: UIResponder, UIApplicationDelegate {\n"
                    "  func application(\n"
                    "    _ application: UIApplication,\n"
                    "    didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil\n"
                    "  ) -> Bool {\n"
                    "    _ = LynxView.self\n"
                    "    _ = LynxInspectorOwner.self\n"
                    "    _ = NSClassFromString(\"LynxDebugBridge\")\n"
                    "    return volta_smoke_link_check() >= 0 && volta_smoke_devtool_service_check() >= 0\n"
                    "  }\n"
                    "}\n"
                ),
                "SmokeVoltaOps.c": (
                    "#include <stdint.h>\n"
                    "extern void volta_set_host_vtable(const void* vtable);\n"
                    "extern int32_t volta_emit_stream_event(int32_t id, int32_t code, const void* payload, uint32_t argc);\n"
                    "extern void volta_complete_async(void* ctx, int32_t status, const void* val);\n"
                    "__attribute__((used)) int32_t volta_smoke_link_check(void) {\n"
                    "  volta_set_host_vtable(0);\n"
                    "  volta_complete_async(0, 0, 0);\n"
                    "  return volta_emit_stream_event(0, 0, 0, 0);\n"
                    "}\n"
                ),
                "SmokeDevtoolServiceCheck.m": (
                    "#import <Foundation/Foundation.h>\n"
                    "#import <LynxService/LynxDevToolService.h>\n"
                    "int32_t volta_smoke_devtool_service_check(void) {\n"
                    "  return [LynxDevToolService class] != Nil ? 1 : 0;\n"
                    "}\n"
                ),
            },
            swift_version="6.0",
        )
        (dev_app_dir / "Podfile").write_text(
            f"""source 'https://cdn.cocoapods.org/'
platform :ios, '17.0'
use_frameworks! :linkage => :static
project 'VoltaPrebuiltSmokeDevtool.xcodeproj'

target 'VoltaPrebuiltSmokeDevtool' do
  pod 'Lynx/Framework', :path => {pods_q}
  pod 'LynxBase', :path => {pods_q}
  pod 'LynxServiceAPI', :path => {pods_q}
  pod 'LynxDevtool', :path => {pods_q}, :configurations => ['Debug']
  pod 'LynxServiceDevtool', :path => {pods_q}, :configurations => ['Debug']
  pod 'PrimJS', :path => {primjs_q}
end

post_install do |installer|
  installer.pods_project.targets.each do |target|
    target.build_configurations.each do |config|
      config.build_settings['IPHONEOS_DEPLOYMENT_TARGET'] = '17.0'
      config.build_settings['CODE_SIGNING_ALLOWED'] = 'NO'
      config.build_settings['GCC_TREAT_WARNINGS_AS_ERRORS'] = 'NO'
    end
  end
end
""",
            encoding="utf-8",
        )
        run(
            ["bundle", "exec", "pod", "install", f"--project-directory={dev_app_dir}"],
            cwd=lynx_root,
            env=env,
        )
        for sdk, arch in (("iphonesimulator", "arm64"), ("iphonesimulator", "x86_64"), ("iphoneos", "arm64")):
            run(
                [
                    "xcodebuild",
                    "-workspace",
                    str(dev_app_dir / "VoltaPrebuiltSmokeDevtool.xcworkspace"),
                    "-scheme",
                    "VoltaPrebuiltSmokeDevtool",
                    "-configuration",
                    "Debug",
                    "-sdk",
                    sdk,
                    "-derivedDataPath",
                    str(smoke_dir / f"DerivedData-devtool-{sdk}-{arch}"),
                    "CODE_SIGNING_ALLOWED=NO",
                    f"ARCHS={arch}",
                    "build",
                ]
            )


def cmd_package(args) -> int:
    lynx_root = args.lynx_root.resolve()
    work_dir = args.work_dir.resolve()
    dist_dir = args.dist_dir.resolve()
    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)
    dist_dir.mkdir(parents=True, exist_ok=True)

    slices = {}
    for key, tar_path in (
        ("iphoneos-arm64", args.device_arm64_tar),
        ("iphonesimulator-arm64", args.sim_arm64_tar),
        ("iphonesimulator-x86_64", args.sim_x86_64_tar),
    ):
        out_dir = work_dir / "slices" / key
        out_dir.mkdir(parents=True)
        run(["tar", "-xzf", str(tar_path.resolve()), "-C", str(out_dir)])
        slices[key] = out_dir

    xc_dir = work_dir / "xcframeworks"
    sim_dir = work_dir / "sim-universal"
    xc_dir.mkdir(parents=True)
    sim_dir.mkdir(parents=True)

    all_frameworks = FRAMEWORKS + (DEVTOOL_FRAMEWORKS if args.with_devtool else ())
    for fw_name in all_frameworks:
        device_fw = slices["iphoneos-arm64"] / f"{fw_name}.framework"
        sim_arm64_fw = slices["iphonesimulator-arm64"] / f"{fw_name}.framework"
        sim_x86_64_fw = slices["iphonesimulator-x86_64"] / f"{fw_name}.framework"
        sim_uni_fw = sim_dir / f"{fw_name}.framework"
        merge_simulator_framework(sim_arm64_fw, sim_x86_64_fw, sim_uni_fw)
        run(
            [
                "xcodebuild",
                "-create-xcframework",
                "-framework",
                str(device_fw),
                "-framework",
                str(sim_uni_fw),
                "-output",
                str(xc_dir / f"{fw_name}.xcframework"),
            ]
        )

    symbol_report = verify_xcframework_volta_symbols(xc_dir / "Lynx.xcframework")

    lynx_core_js = slices["iphoneos-arm64"] / "lynx_core.js"
    if not lynx_core_js.is_file():
        raise FileNotFoundError(f"Missing lynx_core.js inside device slice archive: {lynx_core_js}")
    volta_header = lynx_root / "core/volta/volta_spark_ops.h"
    if not volta_header.is_file():
        raise FileNotFoundError(f"Missing volta_spark_ops.h: {volta_header}")

    stage_dir = work_dir / "pods-stage"
    stage_dir.mkdir(parents=True)
    for name in FRAMEWORKS:
        dst_xc = stage_dir / name / "Frameworks" / f"{name}.xcframework"
        dst_xc.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(xc_dir / f"{name}.xcframework", dst_xc, symlinks=True)

    if args.with_devtool:
        for fw_name in ("LynxDevtool", "BaseDevtool"):
            dst_xc = stage_dir / "LynxDevtool" / "Frameworks" / f"{fw_name}.xcframework"
            dst_xc.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(xc_dir / f"{fw_name}.xcframework", dst_xc, symlinks=True)
        svc_xc = stage_dir / "LynxServiceDevtool" / "Frameworks" / "LynxServiceDevtool.xcframework"
        svc_xc.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(xc_dir / "LynxServiceDevtool.xcframework", svc_xc, symlinks=True)

        devtool_res_dir = stage_dir / "LynxDevtool" / "Resources"
        devtool_res_dir.mkdir(parents=True, exist_ok=True)
        for bundle_name in DEVTOOL_BUNDLES:
            bundle_src = slices["iphoneos-arm64"] / "bundles" / f"{bundle_name}.bundle"
            if not bundle_src.is_dir():
                raise FileNotFoundError(
                    f"Missing {bundle_name}.bundle inside device slice archive: {bundle_src}"
                )
            shutil.copytree(
                bundle_src,
                devtool_res_dir / f"{bundle_name}.bundle",
                symlinks=True,
            )

    res_dir = stage_dir / "Lynx" / "Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(lynx_core_js, res_dir / "lynx_core.js")

    hdr_dir = stage_dir / "Lynx" / "Headers"
    hdr_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(volta_header, hdr_dir / "volta_spark_ops.h")

    zip_name = f"lynx-ios-pods-{args.release_tag}.zip"
    podspecs = write_prebuilt_podspecs(
        stage_dir,
        args.version,
        args.repository,
        args.release_tag,
        zip_name,
        with_devtool=args.with_devtool,
    )

    zip_path = dist_dir / zip_name
    if zip_path.exists():
        zip_path.unlink()
    top_entries = sorted(p.name for p in stage_dir.iterdir())
    run(["zip", "-qry", str(zip_path), *top_entries], cwd=stage_dir)

    if not args.skip_smoke:
        smoke_test_prebuilt_zip(
            lynx_root=lynx_root,
            zip_path=zip_path,
            smoke_dir=work_dir / "prebuilt-smoke",
            primjs_zip=args.primjs_zip.resolve() if args.primjs_zip else None,
            primjs_root=args.primjs_root.resolve() if args.primjs_root else None,
            with_devtool=args.with_devtool,
        )

    sha256 = file_sha256(zip_path)
    manifest = {
        "repo": args.repository,
        "release_tag": args.release_tag,
        "version": args.version,
        "artifact": zip_path.name,
        "bytes": zip_path.stat().st_size,
        "sha256": sha256,
        "podspecs": podspecs,
        "with_devtool": args.with_devtool,
        "nm_verified": True,
        "volta_symbols": symbol_report,
    }
    manifest_path = dist_dir / f"ios-build-manifest-{args.release_tag}.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(manifest, indent=2), flush=True)
    return 0


def cmd_strip_repackage(args) -> int:
    lynx_root = args.lynx_root.resolve()
    work_dir = args.work_dir.resolve()
    dist_dir = args.dist_dir.resolve()
    source_zip = args.source_zip.resolve()
    if work_dir.exists():
        shutil.rmtree(work_dir)
    stage_dir = work_dir / "pods-stage"
    stage_dir.mkdir(parents=True)
    dist_dir.mkdir(parents=True, exist_ok=True)

    run(["unzip", "-oq", str(source_zip), "-d", str(stage_dir)])

    with_devtool = args.with_devtool or (stage_dir / "LynxDevtool.podspec").is_file()
    xc_paths = [stage_dir / name / "Frameworks" / f"{name}.xcframework" for name in FRAMEWORKS]
    if with_devtool:
        xc_paths.extend(
            [
                stage_dir / "LynxDevtool" / "Frameworks" / "LynxDevtool.xcframework",
                stage_dir / "LynxDevtool" / "Frameworks" / "BaseDevtool.xcframework",
                stage_dir / "LynxServiceDevtool" / "Frameworks" / "LynxServiceDevtool.xcframework",
            ]
        )

    for xc_path in xc_paths:
        if not xc_path.is_dir():
            continue
        with (xc_path / "Info.plist").open("rb") as fh:
            plist = plistlib.load(fh)
        for lib in plist.get("AvailableLibraries", []):
            fw_dir = xc_path / lib["LibraryIdentifier"] / lib["LibraryPath"]
            binary = fw_dir / fw_dir.stem
            before = binary.stat().st_size
            run(["strip", "-S", str(binary)])
            after = binary.stat().st_size
            print(
                f"strip -S {binary.relative_to(stage_dir)}: "
                f"{before // (1024 * 1024)} MiB -> {after // (1024 * 1024)} MiB",
                flush=True,
            )

    symbol_report = verify_xcframework_volta_symbols(
        stage_dir / "Lynx" / "Frameworks" / "Lynx.xcframework"
    )

    zip_name = f"lynx-ios-pods-{args.release_tag}.zip"
    podspecs = write_prebuilt_podspecs(
        stage_dir,
        args.version,
        args.repository,
        args.release_tag,
        zip_name,
        with_devtool=with_devtool,
    )

    zip_path = dist_dir / zip_name
    if zip_path.exists():
        zip_path.unlink()
    top_entries = sorted(p.name for p in stage_dir.iterdir())
    run(["zip", "-qry", str(zip_path), *top_entries], cwd=stage_dir)

    if not args.skip_smoke:
        smoke_test_prebuilt_zip(
            lynx_root=lynx_root,
            zip_path=zip_path,
            smoke_dir=work_dir / "prebuilt-smoke",
            primjs_zip=args.primjs_zip.resolve() if args.primjs_zip else None,
            primjs_root=args.primjs_root.resolve() if args.primjs_root else None,
            with_devtool=with_devtool,
        )

    sha256 = file_sha256(zip_path)
    manifest = {
        "repo": args.repository,
        "release_tag": args.release_tag,
        "version": args.version,
        "artifact": zip_path.name,
        "bytes": zip_path.stat().st_size,
        "sha256": sha256,
        "podspecs": podspecs,
        "with_devtool": with_devtool,
        "nm_verified": True,
        "stripped_debug_symbols": True,
        "volta_symbols": symbol_report,
    }
    manifest_path = dist_dir / f"ios-build-manifest-{args.release_tag}.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(manifest, indent=2), flush=True)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)

    p_slice = sub.add_parser("build-slice")
    p_slice.add_argument("--lynx-root", type=Path, required=True)
    p_slice.add_argument("--primjs-root", type=Path, required=True)
    p_slice.add_argument("--work-dir", type=Path, required=True)
    p_slice.add_argument("--sdk", choices=("iphoneos", "iphonesimulator"), required=True)
    p_slice.add_argument("--arch", choices=("arm64", "x86_64"), required=True)
    p_slice.add_argument("--output-tar", type=Path, required=True)
    p_slice.add_argument("--with-devtool", action="store_true")
    p_slice.set_defaults(func=cmd_build_slice)

    p_pkg = sub.add_parser("package")
    p_pkg.add_argument("--lynx-root", type=Path, required=True)
    p_pkg.add_argument("--work-dir", type=Path, required=True)
    p_pkg.add_argument("--dist-dir", type=Path, required=True)
    p_pkg.add_argument("--device-arm64-tar", type=Path, required=True)
    p_pkg.add_argument("--sim-arm64-tar", type=Path, required=True)
    p_pkg.add_argument("--sim-x86-64-tar", type=Path, required=True)
    p_pkg.add_argument("--primjs-zip", type=Path, default=None)
    p_pkg.add_argument("--primjs-root", type=Path, default=None)
    p_pkg.add_argument("--version", required=True)
    p_pkg.add_argument("--release-tag", required=True)
    p_pkg.add_argument("--repository", required=True)
    p_pkg.add_argument("--skip-smoke", action="store_true")
    p_pkg.add_argument("--with-devtool", action="store_true")
    p_pkg.set_defaults(func=cmd_package)

    p_strip = sub.add_parser("strip-repackage")
    p_strip.add_argument("--lynx-root", type=Path, required=True)
    p_strip.add_argument("--source-zip", type=Path, required=True)
    p_strip.add_argument("--work-dir", type=Path, required=True)
    p_strip.add_argument("--dist-dir", type=Path, required=True)
    p_strip.add_argument("--primjs-zip", type=Path, default=None)
    p_strip.add_argument("--primjs-root", type=Path, default=None)
    p_strip.add_argument("--version", required=True)
    p_strip.add_argument("--release-tag", required=True)
    p_strip.add_argument("--repository", required=True)
    p_strip.add_argument("--skip-smoke", action="store_true")
    p_strip.add_argument("--with-devtool", action="store_true")
    p_strip.set_defaults(func=cmd_strip_repackage)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
