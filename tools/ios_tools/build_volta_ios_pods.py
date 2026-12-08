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
REQUIRED_VOLTA_SYMBOLS = (
    "_volta_set_host_vtable",
    "_volta_emit_stream_event",
    "_volta_complete_async",
)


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
    work_dir: Path, lynx_root: Path, primjs_root: Path
) -> None:
    lynx_q = json.dumps(str(lynx_root))
    primjs_q = json.dumps(str(primjs_root))
    podfile = f"""platform :ios, '{IOS_BUILD_DEPLOYMENT_TARGET}'
use_frameworks! :linkage => :static
project 'VoltaLynxBuildHost.xcodeproj'

target 'VoltaLynxBuildHost' do
  pod 'LynxServiceAPI/Core', :path => {lynx_q}
  pod 'LynxServiceAPI/Native', :path => {lynx_q}
  pod 'LynxBase/Framework', :path => {lynx_q}
  pod 'Lynx/Framework', :path => {lynx_q}
  pod 'Lynx/ReleaseResource', :path => {lynx_q}
  pod 'PrimJS/quickjs', :path => {primjs_q}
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
      if target.name == 'Lynx' || target.name == 'PrimJS'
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
    create_source_build_podfile(host_dir, lynx_root, primjs_root)

    env = os.environ.copy()
    env["PACKAGE_ENV"] = "prod"
    env.setdefault("POD_VERSION", "4.5.0-volta-4.5-m6-es2022")
    env["LANG"] = "en_US.UTF-8"
    run(
        ["bundle", "exec", "pod", "install", f"--project-directory={host_dir}"],
        cwd=lynx_root,
        env=env,
    )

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

    for fw_name in FRAMEWORKS:
        built_fw = find_built_framework(products_dir, fw_name)
        prepped = ensure_framework_executable_metadata(
            built_fw, work_dir / "meta-staging" / fw_name
        )
        dst_fw = slice_stage / f"{fw_name}.framework"
        shutil.copytree(prepped, dst_fw, symlinks=True)
        run(["strip", "-S", str(dst_fw / fw_name)])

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
    return ["Lynx.podspec", "LynxBase.podspec", "LynxServiceAPI.podspec"]


def smoke_test_prebuilt_zip(
    lynx_root: Path,
    zip_path: Path,
    smoke_dir: Path,
    primjs_zip: Path | None = None,
    primjs_root: Path | None = None,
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

    for fw_name in FRAMEWORKS:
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

    res_dir = stage_dir / "Lynx" / "Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(lynx_core_js, res_dir / "lynx_core.js")

    hdr_dir = stage_dir / "Lynx" / "Headers"
    hdr_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(volta_header, hdr_dir / "volta_spark_ops.h")

    zip_name = f"lynx-ios-pods-{args.release_tag}.zip"
    podspecs = write_prebuilt_podspecs(
        stage_dir, args.version, args.repository, args.release_tag, zip_name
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

    for name in FRAMEWORKS:
        xc_path = stage_dir / name / "Frameworks" / f"{name}.xcframework"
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
        stage_dir, args.version, args.repository, args.release_tag, zip_name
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
    p_strip.set_defaults(func=cmd_strip_repackage)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
