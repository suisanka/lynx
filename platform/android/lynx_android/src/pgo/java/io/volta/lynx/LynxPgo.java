// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.
package io.volta.lynx;

public final class LynxPgo {
  static {
    System.loadLibrary("lynx");
  }

  private LynxPgo() {}

  public static native int flush(String path);
}
