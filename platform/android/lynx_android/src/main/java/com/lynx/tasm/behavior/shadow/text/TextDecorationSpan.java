// Copyright 2022 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

package com.lynx.tasm.behavior.shadow.text;

import android.text.TextPaint;
import android.text.style.CharacterStyle;

public class TextDecorationSpan extends CharacterStyle {
  public boolean mUnderline;

  public boolean mLineThrough;

  public int mTextDecorationStyle;

  public int mTextDecorationColor;

  public TextDecorationSpan(
      boolean underline, boolean lineThrough, int textDecorationStyle, int textDecorationColor) {
    this.mUnderline = underline;
    this.mLineThrough = lineThrough;
    this.mTextDecorationStyle = textDecorationStyle;
    this.mTextDecorationColor = textDecorationColor;
  }

  @Override
  public void updateDrawState(TextPaint textPaint) {}

  @Override
  public boolean equals(Object o) {
    if (this == o) {
      return true;
    }
    if (!(o instanceof TextDecorationSpan)) {
      return false;
    }
    TextDecorationSpan other = (TextDecorationSpan) o;
    return mUnderline == other.mUnderline && mLineThrough == other.mLineThrough
        && mTextDecorationStyle == other.mTextDecorationStyle
        && mTextDecorationColor == other.mTextDecorationColor;
  }

  @Override
  public int hashCode() {
    int result = (mUnderline ? 1 : 0);
    result = 31 * result + (mLineThrough ? 1 : 0);
    result = 31 * result + mTextDecorationStyle;
    result = 31 * result + mTextDecorationColor;
    return result;
  }
}
