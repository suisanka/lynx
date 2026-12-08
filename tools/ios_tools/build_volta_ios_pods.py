#!/usr/bin/env python3
# Copyright 2026 The Lynx Authors. All rights reserved.
# Licensed under the Apache License Version 2.0 that can be found in the
# LICENSE file in the root directory of this source tree.

"""Build, verify, and package prebuilt Volta iOS CocoaPods XCFrameworks.

Builds Release static XCFrameworks (device arm64 + simulator arm64/x86_64) for:
  - LynxServiceAPI
  - LynxBase
  - Lynx (including Lynx/Framework and Lynx/ReleaseResource)

Verifies via `nm -gU` that the three Volta Spark Ops C ABI entrypoints
(`_volta_set_host_vtable`, `_volta_emit_stream_event`, `_volta_complete_async`)
are globally exported in both device and simulator slices, packages a flat-root
CocoaPods zip (`lynx-ios-pods-<release_tag>.zip`), and runs a real `pod install`
+ `xcodebuild` Swift/C smoke verification against the extracted zip.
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


def build_xcframeworks(
    lynx_root: Path, primjs_root: Path, work_dir: Path, xc_dir: Path
) -> None:
    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)
    if xc_dir.exists():
        shutil.rmtree(xc_dir)
    xc_dir.mkdir(parents=True)

    create_xcode_host_project(
        work_dir,
        lynx_root,
        "VoltaLynxBuildHost",
        IOS_BUILD_DEPLOYMENT_TARGET,
        {
            "main.m": "#import <UIKit/UIKit.h>\nint main(int argc, char **argv) { return 0; }\n"
        },
    )
    create_source_build_podfile(work_dir, lynx_root, primjs_root)

    env = os.environ.copy()
    env["PACKAGE_ENV"] = "prod"
    env.setdefault("POD_VERSION", "4.5.0-volta-4.5-m6-es2022")
    env["LANG"] = "en_US.UTF-8"
    run(
        ["bundle", "exec", "pod", "install", f"--project-directory={work_dir}"],
        cwd=lynx_root,
        env=env,
    )

    products = {}
    for sdk, archs in (("iphoneos", ("arm64",)), ("iphonesimulator", ("arm64", "x86_64"))):
        derived_data = work_dir / f"DerivedData-{sdk}"
        run(
            [
                "xcodebuild",
                "-workspace",
                str(work_dir / "VoltaLynxBuildHost.xcworkspace"),
                "-scheme",
                "VoltaLynxBuildHost",
                "-configuration",
                "Release",
                "-sdk",
                sdk,
                "-derivedDataPath",
                str(derived_data),
                "CODE_SIGNING_ALLOWED=NO",
                "ONLY_ACTIVE_ARCH=NO",
                f"ARCHS={' '.join(archs)}",
                "build",
            ]
        )
        products[sdk] = derived_data / "Build" / "Products" / f"Release-{sdk}"

    for fw_name in ("LynxServiceAPI", "LynxBase", "Lynx"):
        staging = work_dir / "staging" / fw_name
        device_fw = ensure_framework_executable_metadata(
            find_built_framework(products["iphoneos"], fw_name), staging / "iphoneos"
        )
        sim_fw = ensure_framework_executable_metadata(
            find_built_framework(products["iphonesimulator"], fw_name),
            staging / "iphonesimulator",
        )
        out_xc = xc_dir / f"{fw_name}.xcframework"
        run(
            [
                "xcodebuild",
                "-create-xcframework",
                "-framework",
                str(device_fw),
                "-framework",
                str(sim_fw),
                "-output",
                str(out_xc),
            ]
        )


def verify_volta_symbols(lynx_xcframework: Path) -> dict:
    """Verify required Volta C ABI symbols are globally exported in all slices."""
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
            proc = run(
                ["nm", "-arch", arch, "-gU", str(binary)], capture_output=True
            )
            defined_global = set()
            for line in proc.stdout.splitlines():
                match = re.search(r"\b([A-Z])\s+(_volta_\w+)$", line.strip())
                if match:
                    sym_type, sym_name = match.group(1), match.group(2)
                    if sym_type == "T":
                        defined_global.add(sym_name)

            missing = [s for s in REQUIRED_VOLTA_SYMBOLS if s not in defined_global]
            slice_key = f"{lib_id}:{arch}"
            report[slice_key] = sorted(defined_global)
            print(
                f"nm -arch {arch} -gU {binary.relative_to(lynx_xcframework)}: "
                f"found {sorted(defined_global)}",
                flush=True,
            )
            if missing:
                raise RuntimeError(
                    f"Missing globally exported Volta C ABI symbols in {slice_key}: {missing}"
                )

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


def package_pods_zip(
    lynx_root: Path,
    xc_dir: Path,
    stage_dir: Path,
    dist_dir: Path,
    version: str,
    repository: str,
    release_tag: str,
) -> tuple[Path, list[str]]:
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True)
    dist_dir.mkdir(parents=True, exist_ok=True)

    lynx_core_js = lynx_root / "platform/darwin/ios/JSAssets/release/lynx_core.js"
    if not lynx_core_js.is_file():
        raise FileNotFoundError(f"Missing generated lynx_core.js: {lynx_core_js}")
    volta_header = lynx_root / "core/volta/volta_spark_ops.h"
    if not volta_header.is_file():
        raise FileNotFoundError(f"Missing volta_spark_ops.h: {volta_header}")

    for name in ("Lynx", "LynxBase", "LynxServiceAPI"):
        src_xc = xc_dir / f"{name}.xcframework"
        dst_xc = stage_dir / name / "Frameworks" / f"{name}.xcframework"
        dst_xc.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(src_xc, dst_xc, symlinks=True)

    res_dir = stage_dir / "Lynx" / "Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(lynx_core_js, res_dir / "lynx_core.js")

    hdr_dir = stage_dir / "Lynx" / "Headers"
    hdr_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(volta_header, hdr_dir / "volta_spark_ops.h")

    zip_name = f"lynx-ios-pods-{release_tag}.zip"
    podspecs = write_prebuilt_podspecs(
        stage_dir, version, repository, release_tag, zip_name
    )

    zip_path = dist_dir / zip_name
    if zip_path.exists():
        zip_path.unlink()
    top_entries = sorted(p.name for p in stage_dir.iterdir())
    run(["zip", "-qry", str(zip_path), *top_entries], cwd=stage_dir)
    return zip_path, podspecs


def smoke_test_prebuilt_zip(
    lynx_root: Path, primjs_root: Path, zip_path: Path, smoke_dir: Path
) -> None:
    if smoke_dir.exists():
        shutil.rmtree(smoke_dir)
    pods_dir = smoke_dir / "ios-pods"
    app_dir = smoke_dir / "app"
    pods_dir.mkdir(parents=True)
    app_dir.mkdir(parents=True)

    run(["unzip", "-oq", str(zip_path), "-d", str(pods_dir)])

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
    primjs_q = json.dumps(str(primjs_root))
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
    env.setdefault("POD_VERSION", "4.5.0-volta-4.5-m6-es2022")
    env["LANG"] = "en_US.UTF-8"
    run(
        ["bundle", "exec", "pod", "install", f"--project-directory={app_dir}"],
        cwd=lynx_root,
        env=env,
    )

    for sdk in ("iphonesimulator", "iphoneos"):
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
                str(smoke_dir / f"DerivedData-{sdk}"),
                "CODE_SIGNING_ALLOWED=NO",
                "ARCHS=arm64",
                "build",
            ]
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--lynx-root", type=Path, required=True)
    parser.add_argument("--primjs-root", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--dist-dir", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--release-tag", required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--skip-smoke", action="store_true")
    args = parser.parse_args()

    lynx_root = args.lynx_root.resolve()
    primjs_root = args.primjs_root.resolve()
    work_dir = args.work_dir.resolve()
    dist_dir = args.dist_dir.resolve()

    xc_dir = work_dir / "xcframeworks"
    build_xcframeworks(lynx_root, primjs_root, work_dir / "xcode-host", xc_dir)
    symbol_report = verify_volta_symbols(xc_dir / "Lynx.xcframework")

    zip_path, podspecs = package_pods_zip(
        lynx_root=lynx_root,
        xc_dir=xc_dir,
        stage_dir=work_dir / "pods-stage",
        dist_dir=dist_dir,
        version=args.version,
        repository=args.repository,
        release_tag=args.release_tag,
    )

    if not args.skip_smoke:
        smoke_test_prebuilt_zip(
            lynx_root=lynx_root,
            primjs_root=primjs_root,
            zip_path=zip_path,
            smoke_dir=work_dir / "prebuilt-smoke",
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


if __name__ == "__main__":
    sys.exit(main())
