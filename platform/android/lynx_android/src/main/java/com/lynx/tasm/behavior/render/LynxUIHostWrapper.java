// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.
package com.lynx.tasm.behavior.render;

import android.graphics.Canvas;
import android.graphics.Rect;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.widget.FrameLayout;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import com.lynx.tasm.behavior.LynxContext;
import com.lynx.tasm.behavior.ui.LynxUI;

/**
 * Lightweight {@link IRendererHost} wrapper for legacy/custom {@link LynxUI} components
 * whose underlying Android {@link View} does not directly implement {@link IRendererHost}.
 * Preserves visibility, layout, and FLR display-list painting instead of discarding the UI.
 */
public class LynxUIHostWrapper extends FrameLayout implements IRendererHost {
  @Nullable private final LynxUI<?> mUI;
  @Nullable private View mContentView;
  @Nullable private Renderer mRenderer;

  public LynxUIHostWrapper(
      @NonNull LynxContext context, @Nullable LynxUI<?> ui, @NonNull View contentView) {
    super(context);
    mUI = ui;
    mContentView = contentView;
    setWillNotDraw(false);
    setClipChildren(false);
    ViewParent existingParent = contentView.getParent();
    if (existingParent instanceof ViewGroup) {
      ((ViewGroup) existingParent).removeView(contentView);
    }
    addView(contentView,
        new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
  }

  @Nullable
  public LynxUI<?> getHostedUI() {
    return mUI;
  }

  @Nullable
  public View getContentView() {
    return mContentView;
  }

  void detachContentView() {
    if (mContentView != null && mContentView.getParent() == this) {
      removeView(mContentView);
    }
    mContentView = null;
  }

  @Override
  public Renderer createRenderer(PlatformRendererContext platformRendererContext, int sign) {
    return new Renderer(platformRendererContext, sign);
  }

  @Override
  public void setRenderer(Renderer renderer) {
    mRenderer = renderer;
  }

  @Override
  public Renderer getRenderer() {
    return mRenderer;
  }

  @Override
  public View getView() {
    return this;
  }

  @Override
  public ViewGroup getRendererChildViewGroup() {
    return this;
  }

  @Override
  public boolean onTouchEvent(MotionEvent event) {
    return (mRenderer != null && mRenderer.isNativeInteractionEnabled())
        || super.onTouchEvent(event);
  }

  @Override
  protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
    int width = MeasureSpec.getSize(widthMeasureSpec);
    int height = MeasureSpec.getSize(heightMeasureSpec);
    if (mRenderer != null) {
      Rect frame = mRenderer.getLynxFrame();
      width = frame.width();
      height = frame.height();
    }
    setMeasuredDimension(width, height);
    if (mContentView != null && mContentView.getParent() == this) {
      mContentView.measure(MeasureSpec.makeMeasureSpec(width, MeasureSpec.EXACTLY),
          MeasureSpec.makeMeasureSpec(height, MeasureSpec.EXACTLY));
    }
    if (mRenderer != null) {
      mRenderer.onMeasure(widthMeasureSpec, heightMeasureSpec);
    }
  }

  @Override
  protected void onLayout(boolean changed, int l, int t, int r, int b) {
    int width = r - l;
    int height = b - t;
    if (mContentView != null && mContentView.getParent() == this) {
      mContentView.layout(0, 0, width, height);
    }
    if (mRenderer != null) {
      mRenderer.onLayout(changed, l, t, r, b);
    }
  }

  @Override
  protected void onDraw(Canvas canvas) {
    if (mRenderer != null) {
      mRenderer.onDraw(canvas);
    } else {
      super.onDraw(canvas);
    }
  }

  @Override
  protected boolean drawChild(Canvas canvas, View child, long drawingTime) {
    if (mRenderer != null && child instanceof IRendererHost) {
      mRenderer.beforeDrawChild(canvas, child);
      boolean ret = super.drawChild(canvas, child, drawingTime);
      mRenderer.afterDrawChild(canvas, child);
      return ret;
    }
    return super.drawChild(canvas, child, drawingTime);
  }

  @Override
  protected void dispatchDraw(Canvas canvas) {
    super.dispatchDraw(canvas);
    if (mRenderer != null) {
      mRenderer.afterDispatchDraw(canvas);
    }
  }
}
