// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

package com.lynx.tasm.volta;

import androidx.annotation.Keep;
import androidx.annotation.Nullable;

/**
 * Pure Java/Kotlin SPI bridging Lynx's native `__volta` host ops and stream
 * events on both MTS (PrimJS) and BTS (PrimJS/V8/JSC).
 */
@Keep
public final class VoltaSparkBridge {
  @Keep
  public interface VoltaHostHandler {
    int op(int instanceId, int opId, int a0, int a1, int a2, int a3);

    @Nullable
    Object callSync(int instanceId, int opId, @Nullable Object[] args);

    void callAsync(
        int instanceId, int opId, @Nullable Object[] args, long promiseHandle);
  }

  private static volatile VoltaHostHandler sHandler;

  private VoltaSparkBridge() {}

  public static void setHostHandler(@Nullable VoltaHostHandler handler) {
    sHandler = handler;
    nativeSetHostHandler(handler);
  }

  @Nullable
  public static VoltaHostHandler getHostHandler() {
    return sHandler;
  }

  public static void resolveAsync(
      long promiseHandle, int statusCode, @Nullable Object resultOrError) {
    nativeResolveAsync(promiseHandle, statusCode, resultOrError);
  }

  public static boolean emitStream(
      int instanceId, int evtCode, @Nullable Object[] payload) {
    return nativeEmitStream(instanceId, evtCode, payload) != 0;
  }

  private static native void nativeSetHostHandler(
      @Nullable VoltaHostHandler handler);

  private static native void nativeResolveAsync(
      long promiseHandle, int statusCode, @Nullable Object resultOrError);

  private static native int nativeEmitStream(
      int instanceId, int evtCode, @Nullable Object[] payload);
}
