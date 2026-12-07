/**
 * Copyright (c) 2015-present, Facebook, Inc.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

package com.lynx.tasm.behavior.shadow.text;

import android.os.Build;
import android.text.TextPaint;
import android.text.style.CharacterStyle;
import com.lynx.tasm.behavior.ui.ShadowData;
import java.util.Objects;

public class ShadowStyleSpan extends CharacterStyle {
  private final ShadowData mTextShadow;

  public ShadowStyleSpan(ShadowData textShadow) {
    mTextShadow = textShadow;
  }

  @Override
  public void updateDrawState(TextPaint textPaint) {
    float blurRadius = mTextShadow.blurRadius;

    // make sure blurRadius in range (0, 25]
    // solve this https://t.wtturl.cn/NxU4vLm/
    blurRadius = Math.max(0.01f, blurRadius);
    if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.M) {
      blurRadius = Math.min(blurRadius, 25.f);
    }

    textPaint.setShadowLayer(
        blurRadius, mTextShadow.offsetX, mTextShadow.offsetY, mTextShadow.color);
  }

  @Override
  public boolean equals(Object o) {
    if (this == o) {
      return true;
    }
    if (!(o instanceof ShadowStyleSpan)) {
      return false;
    }
    ShadowStyleSpan other = (ShadowStyleSpan) o;
    return Objects.equals(mTextShadow, other.mTextShadow);
  }

  @Override
  public int hashCode() {
    return Objects.hashCode(mTextShadow);
  }
}
