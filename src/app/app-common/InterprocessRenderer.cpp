// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include <VDXROVR/CreateTabActions.hpp>
#include <VDXROVR/CursorClickableRegions.hpp>
#include <VDXROVR/CursorEvent.hpp>
#include <VDXROVR/CursorRenderer.hpp>
#include <VDXROVR/D3D11.hpp>
#include <VDXROVR/GetSystemColor.hpp>
#include <VDXROVR/BrowserTab.hpp>
#include <VDXROVR/ITab.hpp>
#include <VDXROVR/InterprocessRenderer.hpp>
#include <VDXROVR/KneeboardState.hpp>
#include <VDXROVR/KneeboardView.hpp>
#include <VDXROVR/SpriteAtlas.hpp>
#include <VDXROVR/TabView.hpp>
#include <VDXROVR/TabsList.hpp>
#include <VDXROVR/ToolbarAction.hpp>
#include <VDXROVR/WindowCaptureTab.hpp>

#include <VDXROVR/dprint.hpp>
#include <VDXROVR/hresult.hpp>
#include <VDXROVR/scope_exit.hpp>
#include <VDXROVR/tracing.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <format>
#include <mutex>
#include <ranges>

#include <DirectXColors.h>
#include <d3d11_4.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wincodec.h>

namespace VDXROVR {

void InterprocessRenderer::SubmitFrame(
  const std::vector<SHM::LayerConfig>& shmLayers,
  uint64_t /*inputLayerID*/) noexcept {
  if (!mSHM) {
    return;
  }

  VDXROVR_TraceLoggingScopedActivity(
    activity, "InterprocessRenderer::SubmitFrame()");

  auto ctx = mDXR->mD3D11ImmediateContext.get();
  const D3D11_BOX srcBox {
    0,
    0,
    0,
    static_cast<UINT>(mCanvasSize.mWidth),
    static_cast<UINT>(mCanvasSize.mHeight),
    1,
  };

  auto srcTexture = mCanvas->d3d().texture();

  TraceLoggingWriteTagged(activity, "AcquireSHMLock/start");
  const std::unique_lock shmLock(mSHM);
  TraceLoggingWriteTagged(activity, "AcquireSHMLock/stop");

  auto ipcTextureInfo = mSHM.BeginFrame();
  auto destResources =
    this->GetIPCTextureResources(ipcTextureInfo.mTextureIndex, mCanvasSize);

  auto fence = destResources->mFence.get();
  {
    VDXROVR_TraceLoggingScope(
      "CopyFromCanvas",
      TraceLoggingValue(ipcTextureInfo.mTextureIndex, "TextureIndex"),
      TraceLoggingValue(ipcTextureInfo.mFenceOut, "FenceOut"));
    {
      VDXROVR_TraceLoggingScope("CopyFromCanvas/CopySubresourceRegion");
      ctx->CopySubresourceRegion(
        destResources->mTexture.get(), 0, 0, 0, 0, srcTexture, 0, &srcBox);
    }
    {
      VDXROVR_TraceLoggingScope("CopyFromCanvas/FenceOut");
      check_hresult(ctx->Signal(fence, ipcTextureInfo.mFenceOut));
    }
  }

  // There is no active view if every view is hidden in VR
  const auto activeView = mKneeboard->GetActiveInGameView();
  SHM::Config config {
    .mGlobalInputLayerID =
      activeView ? activeView->GetRuntimeID().GetTemporaryValue() : 0,
    .mVR = static_cast<const VRRenderSettings&>(mKneeboard->GetVRSettings()),
    .mTextureSize = destResources->mTextureSize,
  };
  const auto tint = mKneeboard->GetUISettings().mTint;
  if (tint.mEnabled) {
    config.mTint = {
      tint.mRed * tint.mBrightness,
      tint.mGreen * tint.mBrightness,
      tint.mBlue * tint.mBrightness,
      /* alpha = */ 1.0f,
    };
  }

  {
    VDXROVR_TraceLoggingScope("SHMSubmitFrame");
    mSHM.SubmitFrame(
      ipcTextureInfo,
      config,
      shmLayers,
      destResources->mTextureHandle.get(),
      destResources->mFenceHandle.get());
  }
}

uint64_t InterprocessRenderer::GetFrameCountForMetricsOnly() const {
  return mSHM.GetFrameCountForMetricsOnly();
}

void InterprocessRenderer::InitializeCanvas(const PixelSize& size) {
  if (mCanvasSize == size) {
    return;
  }

  VDXROVR_TraceLoggingScope("InterprocessRenderer::InitializeCanvas()");

  if (size.IsEmpty()) [[unlikely]] {
    VDXROVR_BREAK;
    return;
  }

  D3D11_TEXTURE2D_DESC desc {
    .Width = static_cast<UINT>(size.mWidth),
    .Height = static_cast<UINT>(size.mHeight),
    .MipLevels = 1,
    .ArraySize = 1,
    .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
    .SampleDesc = {1, 0},
    .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
  };

  auto device = mDXR->mD3D11Device.get();

  winrt::com_ptr<ID3D11Texture2D> texture;
  check_hresult(device->CreateTexture2D(&desc, nullptr, texture.put()));
  mCanvas =
    RenderTargetWithMultipleIdentities::Create(mDXR, texture, MaxViewCount);
  mCanvasSize = size;

  // Let's force a clean start on the clients, including resetting the session
  // ID
  {
    const std::unique_lock shmLock(mSHM);
    mSHM.Detach();
  }
}

void InterprocessRenderer::PostUserAction(UserAction action) {
  switch (action) {
    case UserAction::TOGGLE_VISIBILITY:
      mVisible = !mVisible;
      break;
    case UserAction::SHOW:
      mVisible = true;
      break;
    case UserAction::HIDE:
      mVisible = false;
      break;
    default:
      VDXROVR_BREAK;
      return;
  }

  // Force an SHM update, even if we don't have new pixels
  if (!mVisible) {
    mPreviousFrameWasVisible = true;
  }

  mKneeboard->SetRepaintNeeded();
}

InterprocessRenderer::IPCTextureResources*
InterprocessRenderer::GetIPCTextureResources(
  uint8_t textureIndex,
  const PixelSize& size) {
  auto& ret = mIPCSwapchain.at(textureIndex);
  if (ret.mTextureSize == size) [[likely]] {
    return &ret;
  }

  VDXROVR_TraceLoggingScopedActivity(
    activity,
    "InterprocessRenderer::GetIPCTextureResources:",
    TraceLoggingValue(textureIndex, "textureIndex"),
    TraceLoggingValue(size.mWidth, "width"),
    TraceLoggingValue(size.mHeight, "height"));

  ret = {};

  auto device = mDXR->mD3D11Device.get();

  D3D11_TEXTURE2D_DESC textureDesc {
    .Width = static_cast<UINT>(size.mWidth),
    .Height = static_cast<UINT>(size.mHeight),
    .MipLevels = 1,
    .ArraySize = 1,
    .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
    .SampleDesc = {1, 0},
    .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
    .MiscFlags =
      D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED,
  };

  check_hresult(
    device->CreateTexture2D(&textureDesc, nullptr, ret.mTexture.put()));
  // Our IPC textures will be used within SHM::SwapchainLength (3) frames, so
  // evicting them from VRAM to RAM will pretty much always cause problems.
  ret.mTexture->SetEvictionPriority(DXGI_RESOURCE_PRIORITY_MAXIMUM);

  check_hresult(device->CreateRenderTargetView(
    ret.mTexture.get(), nullptr, ret.mRenderTargetView.put()));
  check_hresult(ret.mTexture.as<IDXGIResource1>()->CreateSharedHandle(
    nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, ret.mTextureHandle.put()));

  TraceLoggingWriteTagged(activity, "Creating new fence");
  check_hresult(device->CreateFence(
    0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(ret.mFence.put())));
  check_hresult(ret.mFence->CreateSharedHandle(
    nullptr, GENERIC_ALL, nullptr, ret.mFenceHandle.put()));

  ret.mViewport = {
    0,
    0,
    static_cast<FLOAT>(size.mWidth),
    static_cast<FLOAT>(size.mHeight),
    0.0f,
    1.0f,
  };
  ret.mTextureSize = size;

  return &ret;
}

std::shared_ptr<InterprocessRenderer> InterprocessRenderer::Create(
  const audited_ptr<DXResources>& dxr,
  KneeboardState* kneeboard) {
  auto ret = shared_with_final_release(new InterprocessRenderer(dxr));
  ret->Initialize(kneeboard);
  return ret;
}

VDXROVR::fire_and_forget InterprocessRenderer::final_release(
  std::unique_ptr<InterprocessRenderer> it) {
  // Delete in the correct thread
  co_await it->mOwnerThread;
}

std::mutex InterprocessRenderer::sSingleInstance;

InterprocessRenderer::InterprocessRenderer(const audited_ptr<DXResources>& dxr)
  : mInstanceLock(sSingleInstance),
    mDXR(dxr),
    mSHM(dxr->mAdapterLUID) {
  dprint(__FUNCTION__);
}

void InterprocessRenderer::Initialize(KneeboardState* kneeboard) {
  mKneeboard = kneeboard;
}

InterprocessRenderer::~InterprocessRenderer() {
  dprint(__FUNCTION__);
  this->RemoveAllEventListeners();
  {
    // SHM::Writer's destructor will do this, but let's make sure to
    // tear it down before the vtable and other members go - especially
    // the D3D resources
    const std::unique_lock shmLock(mSHM);
    mSHM.Detach();
  }
  {
    const std::unique_lock d2dlock(*mDXR);
    auto ctx = mDXR->mD2DDeviceContext.get();
    ctx->Flush();
    // De-allocate D3D resources while we have the lock
    mIPCSwapchain = {};
    mCanvas = {};
  }
}

task<SHM::LayerConfig> InterprocessRenderer::RenderLayer(
  const ViewRenderInfo& layer,
  const PixelRect& bounds) noexcept {
  VDXROVR_TraceLoggingScope("InterprocessRenderer::RenderLayer");
  const auto view = layer.mView.get();

  SHM::LayerConfig ret {};
  ret.mLayerID = view->GetRuntimeID().GetTemporaryValue();

  if (layer.mVR) {
    ret.mVREnabled = true;
    ret.mVR = *layer.mVR;
    ret.mVR.mLocationOnTexture.mOffset.mX += bounds.mOffset.mX;
    ret.mVR.mLocationOnTexture.mOffset.mY += bounds.mOffset.mY;
  }

  const PixelRect layerRect {bounds.mOffset, layer.mFullSize};
  co_await view->RenderWithChrome(
    mCanvas.get(),
    layerRect,
    layer.mIsActiveForInput);

  co_return ret;
}

task<void> InterprocessRenderer::RenderNow() noexcept {
  if (mRendering.test_and_set()) {
    dprint("Two renders in the same instance");
    VDXROVR_BREAK;
    co_return;
  }

  const scope_exit markDone([this]() { mRendering.clear(); });

  VDXROVR_TraceLoggingScopedActivity(
    activity, "InterprocessRenderer::RenderNow()");

  const auto renderInfos = mKneeboard->GetViewRenderInfo();
  const auto layerCount = renderInfos.size();

  // layerCount == 0 'should' be impossible as it's not meant to be possible to
  // disable the non-VR view for view 1, however a bug in v1.10.0 and v1.10.2
  // could lead to view 1 being fully disabled
  if (layerCount == 0 || !mVisible) {
    if (layerCount == 0) {
      TraceLoggingWriteTagged(activity, "NoLayers");
    } else {
      TraceLoggingWriteTagged(activity, "Invisible");
    }
    if (mSHM && mPreviousFrameWasVisible) {
      std::unique_lock lock(mSHM);
      mSHM.SubmitEmptyFrame();
    }
    mPreviousFrameWasVisible = false;
    co_return;
  }
  mPreviousFrameWasVisible = true;

  const auto viewSizes =
    renderInfos | std::views::transform(&ViewRenderInfo::mFullSize);
  if (!std::ranges::equal(mViewSizes, viewSizes)) {
    mViewSizes = {viewSizes.begin(), viewSizes.end()};
    mSpriteAtlas.emplace(mViewSizes);
  }
  const auto& sprites = mSpriteAtlas.value();
  auto canvasSize = sprites.GetAtlasSize();
  const uint32_t gizmoY = canvasSize.mHeight;
  canvasSize.mWidth = (std::max)(canvasSize.mWidth, 768u);
  canvasSize.mHeight += 680u;

  TraceLoggingWriteTagged(activity, "AcquireDXLock/start");
  const std::unique_lock dxlock(*mDXR);
  TraceLoggingWriteTagged(activity, "AcquireDXLock/stop");
  this->InitializeCanvas(canvasSize);
  mDXR->mD3D11ImmediateContext->ClearRenderTargetView(
    mCanvas->d3d().rtv(), DirectX::Colors::Transparent);

  std::vector<SHM::LayerConfig> shmLayers;
  shmLayers.reserve(layerCount);
  uint64_t inputLayerID = 0;

  for (uint8_t i = 0; i < layerCount; ++i) {
    const auto bounds = sprites.GetRect(i);
    const auto& renderInfo = renderInfos.at(i);
    if (renderInfo.mIsActiveForInput) {
      inputLayerID = renderInfo.mView->GetRuntimeID().GetTemporaryValue();
    }

    mCanvas->SetActiveIdentity(i);

    shmLayers.push_back(co_await this->RenderLayer(renderInfo, bounds));
  }

  try {
    auto d2d = mCanvas->d2d();
    d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    d2d->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    d2d->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    d2d->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    const float gy = static_cast<float>(gizmoY);
    winrt::com_ptr<ID2D1SolidColorBrush> haloBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> cyanBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> whiteBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> darkRingBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> amberBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> goldBrush;
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.22f, 0.74f, 0.97f, 0.30f), haloBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.22f, 0.82f, 0.99f, 0.86f), cyanBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.97f, 0.99f, 1.00f, 0.98f), whiteBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.03f, 0.06f, 0.11f, 0.88f), darkRingBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.96078f, 0.61961f, 0.04314f, 0.95f), amberBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.99216f, 0.87843f, 0.27843f, 1.0f), goldBrush.put()));

    // [0..32]: Laser beam vertical sprite (crisp halo -> bright cyan -> white core)
    d2d->FillRectangle(
      D2D1::RectF(7.0f, gy + 1.0f, 25.0f, gy + 31.0f), haloBrush.get());
    d2d->FillRectangle(
      D2D1::RectF(11.5f, gy + 1.0f, 20.5f, gy + 31.0f), cyanBrush.get());
    d2d->FillRectangle(
      D2D1::RectF(14.0f, gy + 1.0f, 18.0f, gy + 31.0f), whiteBrush.get());

    // [32..64]: High-contrast hit reticle dot (visible on both light and dark UI)
    const D2D1_POINT_2F c {48.0f, gy + 16.0f};
    d2d->FillEllipse(D2D1::Ellipse(c, 13.0f, 13.0f), darkRingBrush.get());
    d2d->FillEllipse(D2D1::Ellipse(c, 9.5f, 9.5f), cyanBrush.get());
    d2d->FillEllipse(D2D1::Ellipse(c, 4.8f, 4.8f), whiteBrush.get());

    // [64..96]: Solid amber swatch for runtime Edit Mode border bars
    d2d->FillRectangle(
      D2D1::RectF(64.0f, gy, 96.0f, gy + 32.0f), amberBrush.get());

    // [96..128]: Solid bright gold swatch for hovered/active corner handles
    d2d->FillRectangle(
      D2D1::RectF(96.0f, gy, 128.0f, gy + 32.0f), goldBrush.get());

    // [128..256]: Pure borderless chevron arrow (no box, no background)
    {
      winrt::com_ptr<ID2D1Factory> d2dFactory;
      d2d->GetFactory(d2dFactory.put());
      winrt::com_ptr<ID2D1StrokeStyle> roundStroke;
      if (d2dFactory) {
        const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
          D2D1_CAP_STYLE_ROUND,
          D2D1_CAP_STYLE_ROUND,
          D2D1_CAP_STYLE_ROUND,
          D2D1_LINE_JOIN_ROUND);
        d2dFactory->CreateStrokeStyle(&props, nullptr, 0, roundStroke.put());
      }
      winrt::com_ptr<ID2D1SolidColorBrush> chevShadowBrush;
      winrt::com_ptr<ID2D1SolidColorBrush> chevBrush;
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.02f, 0.04f, 0.08f, 0.72f), chevShadowBrush.put()));
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.95f, 0.97f, 0.99f, 0.98f), chevBrush.put()));
      const D2D1_POINT_2F pL {156.0f, gy + 11.0f};
      const D2D1_POINT_2F pM {192.0f, gy + 22.0f};
      const D2D1_POINT_2F pR {228.0f, gy + 11.0f};
      d2d->DrawLine(pL, pM, chevShadowBrush.get(), 6.5f, roundStroke.get());
      d2d->DrawLine(pM, pR, chevShadowBrush.get(), 6.5f, roundStroke.get());
      d2d->DrawLine(pL, pM, chevBrush.get(), 4.0f, roundStroke.get());
      d2d->DrawLine(pM, pR, chevBrush.get(), 4.0f, roundStroke.get());
    }

    // [0..768] x [gy+32..gy+104]: In-VR floating 3D Control Bar (mode + distance + multi-tab spawn/close)
    const float dy = gy + 32.0f;
    constexpr float dw = 768.0f;
    constexpr float dh = 72.0f;
    const auto vrSettings = mKneeboard->GetVRSettings();
    const auto& hf = vrSettings.mHeadFollow;
    const auto effectiveMode = GetEffectiveFollowMode(hf);
    const bool isHandMode =
      effectiveMode == VRFollowMode::LeftHand
      || effectiveMode == VRFollowMode::RightHand;
    const bool isHeadMode =
      effectiveMode == VRFollowMode::HeadFollowLazy
      || effectiveMode == VRFollowMode::HeadFollowSmooth
      || effectiveMode == VRFollowMode::HeadLocked;

    winrt::com_ptr<ID2D1SolidColorBrush> dockBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> dockBorderBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> btnInactiveBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> btnActiveBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> btnStrokeBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> textLightBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> textDarkBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> textMutedBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> readoutAccentBrush;
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.035f, 0.055f, 0.095f, 0.94f), dockBgBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      vrSettings.mEditModeEnabled
        ? D2D1::ColorF(0.984f, 0.749f, 0.141f, 0.82f)
        : D2D1::ColorF(0.580f, 0.639f, 0.722f, 0.38f),
      dockBorderBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.118f, 0.161f, 0.231f, 0.84f), btnInactiveBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.851f, 0.467f, 0.024f, 0.94f), btnActiveBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.580f, 0.639f, 0.722f, 0.30f), btnStrokeBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.886f, 0.910f, 0.941f, 1.0f), textLightBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.043f, 0.067f, 0.125f, 1.0f), textDarkBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.580f, 0.639f, 0.722f, 1.0f), textMutedBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      isHandMode
        ? D2D1::ColorF(0.984f, 0.749f, 0.141f, 1.0f)
        : D2D1::ColorF(0.220f, 0.741f, 0.973f, 1.0f),
      readoutAccentBrush.put()));

    d2d->FillRoundedRectangle(
      D2D1::RoundedRect(D2D1::RectF(2.0f, dy + 2.0f, dw - 2.0f, dy + dh - 2.0f), 14.0f, 14.0f),
      dockBgBrush.get());
    d2d->DrawRoundedRectangle(
      D2D1::RoundedRect(D2D1::RectF(2.0f, dy + 2.0f, dw - 2.0f, dy + dh - 2.0f), 14.0f, 14.0f),
      dockBorderBrush.get(),
      2.0f);

    const float divX = dw * 0.535f;
    d2d->DrawLine(
      D2D1::Point2F(divX, dy + 14.0f),
      D2D1::Point2F(divX, dy + dh - 14.0f),
      btnStrokeBrush.get(),
      1.5f);
    const float divX2 = dw * 0.736f;
    d2d->DrawLine(
      D2D1::Point2F(divX2, dy + 14.0f),
      D2D1::Point2F(divX2, dy + dh - 14.0f),
      btnStrokeBrush.get(),
      1.5f);

    winrt::com_ptr<IDWriteTextFormat> btnFormat;
    winrt::com_ptr<IDWriteTextFormat> symFormat;
    winrt::com_ptr<IDWriteTextFormat> readoutFormat;
    winrt::com_ptr<IDWriteTextFormat> subFormat;
    if (mDXR && mDXR->mDWriteFactory) {
      check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
        L"Segoe UI",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        14.5f,
        L"",
        btnFormat.put()));
      check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
        L"Consolas",
        nullptr,
        DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        24.0f,
        L"",
        symFormat.put()));
      check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
        L"Consolas",
        nullptr,
        DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        15.5f,
        L"",
        readoutFormat.put()));
      check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
        L"Segoe UI",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        10.0f,
        L"",
        subFormat.put()));
    }

    const auto drawCenteredText = [&](
      const std::wstring& text,
      IDWriteTextFormat* fmt,
      const D2D1_RECT_F& rect,
      ID2D1SolidColorBrush* brush) {
      if (!fmt || !mDXR || !mDXR->mDWriteFactory) {
        return;
      }
      winrt::com_ptr<IDWriteTextLayout> layout;
      if (FAILED(mDXR->mDWriteFactory->CreateTextLayout(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            fmt,
            (std::max)(1.0f, rect.right - rect.left),
            (std::max)(1.0f, rect.bottom - rect.top),
            layout.put()))) {
        return;
      }
      layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
      layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      d2d->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.get(), brush);
    };

    const std::wstring headLabel = !isHeadMode
      ? L"Head"
      : (effectiveMode == VRFollowMode::HeadFollowSmooth
           ? L"Head\u00B7Sm"
           : (effectiveMode == VRFollowMode::HeadLocked ? L"Head\u00B7HUD"
                                                        : L"Head\u00B7Cn"));
    winrt::com_ptr<ID2D1SolidColorBrush> spawnBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> spawnStrokeBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> spawnTextBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> closeBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> closeStrokeBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> closeTextBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> tabsBtnBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> tabsBtnStrokeBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> tabsBtnTextBrush;
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.063f, 0.290f, 0.220f, 0.92f), spawnBgBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.204f, 0.827f, 0.600f, 0.68f), spawnStrokeBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.655f, 0.953f, 0.816f, 1.0f), spawnTextBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.365f, 0.082f, 0.133f, 0.94f), closeBgBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.984f, 0.443f, 0.522f, 0.72f), closeStrokeBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.996f, 0.804f, 0.827f, 1.0f), closeTextBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.184f, 0.145f, 0.365f, 0.94f), tabsBtnBgBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.655f, 0.545f, 0.980f, 0.78f), tabsBtnStrokeBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.929f, 0.914f, 0.996f, 1.0f), tabsBtnTextBrush.put()));

    enum class DockTone : uint8_t { Default, Active, Tabs, Keyboard, Spawn, Close };
    struct DockBtnSpec {
      float uMin;
      float uMax;
      DockTone tone;
      bool isSym;
      std::wstring label;
    };
    winrt::com_ptr<ID2D1SolidColorBrush> kbBtnBgBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> kbBtnStrokeBrush;
    winrt::com_ptr<ID2D1SolidColorBrush> kbBtnTextBrush;
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.082f, 0.220f, 0.360f, 0.92f), kbBtnBgBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.220f, 0.741f, 0.973f, 0.72f), kbBtnStrokeBrush.put()));
    check_hresult(d2d->CreateSolidColorBrush(
      D2D1::ColorF(0.840f, 0.950f, 1.0f, 1.0f), kbBtnTextBrush.put()));

    const auto& tabMenu = mKneeboard->GetVRTabMenuState();
    const bool canCloseOverlay = shmLayers.size() > 1;
    const bool highlightSharedModes = shmLayers.size() <= 1;
    const std::array<DockBtnSpec, 10> buttons {{
      {0.008f, 0.104f,
       (highlightSharedModes && effectiveMode == VRFollowMode::WorldLocked)
         ? DockTone::Active
         : DockTone::Default,
       false,
       (highlightSharedModes && effectiveMode == VRFollowMode::WorldLocked)
         ? L"\u25CF World"
         : L"World"},
      {0.110f, 0.236f,
       (highlightSharedModes && isHeadMode) ? DockTone::Active : DockTone::Default,
       false,
       highlightSharedModes ? headLabel : L"Head"},
      {0.242f, 0.344f,
       (highlightSharedModes && effectiveMode == VRFollowMode::LeftHand)
         ? DockTone::Active
         : DockTone::Default,
       false,
       (highlightSharedModes && effectiveMode == VRFollowMode::LeftHand)
         ? L"\u00D7 L Hand"
         : L"L Hand"},
      {0.350f, 0.452f,
       (highlightSharedModes && effectiveMode == VRFollowMode::RightHand)
         ? DockTone::Active
         : DockTone::Default,
       false,
       (highlightSharedModes && effectiveMode == VRFollowMode::RightHand)
         ? L"\u00D7 R Hand"
         : L"R Hand"},
      {0.460f, 0.506f, DockTone::Default, true, L"-"},
      {0.576f, 0.622f, DockTone::Default, true, L"+"},
      {0.630f, 0.722f, (tabMenu.mOpen && !tabMenu.mForNewWindow) ? DockTone::Active : DockTone::Tabs, false, L"Tabs"},
      {0.728f, 0.794f, DockTone::Keyboard, false, L"KB"},
      {0.800f, canCloseOverlay ? 0.916f : 0.990f, (tabMenu.mOpen && tabMenu.mForNewWindow) ? DockTone::Active : DockTone::Spawn, false, L"+ Win"},
      {0.922f, 0.990f, DockTone::Close, true, L"\u00D7"},
    }};

    for (size_t bi = 0; bi < buttons.size(); ++bi) {
      const auto& b = buttons[bi];
      if (!canCloseOverlay && b.tone == DockTone::Close) {
        continue;
      }
      const D2D1_RECT_F r = D2D1::RectF(
        b.uMin * dw, dy + 10.0f, b.uMax * dw, dy + dh - 10.0f);
      ID2D1SolidColorBrush* bg = btnInactiveBrush.get();
      ID2D1SolidColorBrush* stroke = btnStrokeBrush.get();
      ID2D1SolidColorBrush* fg = textLightBrush.get();
      float strokeW = 1.25f;
      if (b.tone == DockTone::Active) {
        bg = btnActiveBrush.get();
        stroke = goldBrush.get();
        fg = textDarkBrush.get();
        strokeW = 2.0f;
      } else if (b.tone == DockTone::Tabs) {
        bg = tabsBtnBgBrush.get();
        stroke = tabsBtnStrokeBrush.get();
        fg = tabsBtnTextBrush.get();
        strokeW = 1.5f;
      } else if (b.tone == DockTone::Keyboard) {
        bg = kbBtnBgBrush.get();
        stroke = kbBtnStrokeBrush.get();
        fg = kbBtnTextBrush.get();
        strokeW = 1.5f;
      } else if (b.tone == DockTone::Spawn) {
        bg = spawnBgBrush.get();
        stroke = spawnStrokeBrush.get();
        fg = spawnTextBrush.get();
        strokeW = 1.5f;
      } else if (b.tone == DockTone::Close) {
        bg = closeBgBrush.get();
        stroke = closeStrokeBrush.get();
        fg = closeTextBrush.get();
        strokeW = 1.5f;
      }
      d2d->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), bg);
      d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), stroke, strokeW);
      drawCenteredText(
        b.label, b.isSym ? symFormat.get() : btnFormat.get(), r, fg);
    }

    float distM = 0.55f;
    if (isHandMode) {
      const float handLen = std::hypot(
        hf.mHandOffsetX, std::hypot(hf.mHandOffsetY, hf.mHandOffsetZ));
      distM = std::clamp(handLen > 1e-4f ? handLen : 0.10f, 0.06f, 0.65f);
    } else if (isHeadMode) {
      distM = std::clamp(std::abs(hf.mHeadOffsetZ), 0.20f, 1.35f);
    } else if (!shmLayers.empty()) {
      const auto& p = shmLayers.front().mVR.mPose;
      distM = std::clamp(
        std::hypot(p.mX, std::hypot(p.mEyeY, p.mZ)), 0.20f, 2.0f);
    }
    const int distCm = static_cast<int>(std::lround(distM * 100.0f));
    const std::wstring distStr = std::format(L"{} cm", distCm);
    const D2D1_RECT_F valRect = D2D1::RectF(
      0.508f * dw, dy + 10.0f, 0.574f * dw, dy + 42.0f);
    const D2D1_RECT_F subRect = D2D1::RectF(
      0.508f * dw, dy + 42.0f, 0.574f * dw, dy + 62.0f);
    drawCenteredText(
      distStr, readoutFormat.get(), valRect, readoutAccentBrush.get());
    drawCenteredText(
      isHandMode ? L"HAND" : L"DIST",
      subFormat.get(),
      subRect,
      textMutedBrush.get());

    // [0..768] x [gy+104..gy+360]: Interactive 3D VR Keyboard (EN QWERTY / RU ЙЦУКЕН)
    {
      const float ky = gy + 104.0f;
      constexpr float kw = 768.0f;
      constexpr float kh = 256.0f;
      const bool kbRu = mKneeboard->IsVRKeyboardRu();
      const bool kbShift = mKneeboard->IsVRKeyboardShift();
      const bool kbFocus = mKneeboard->IsVRKeyboardFocusActive();

      d2d->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(2.0f, ky + 2.0f, kw - 2.0f, ky + kh - 2.0f), 14.0f, 14.0f),
        dockBgBrush.get());
      d2d->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(2.0f, ky + 2.0f, kw - 2.0f, ky + kh - 2.0f), 14.0f, 14.0f),
        kbBtnStrokeBrush.get(),
        2.0f);

      winrt::com_ptr<IDWriteTextFormat> kbKeyFormat;
      winrt::com_ptr<IDWriteTextFormat> kbSmallFormat;
      if (mDXR && mDXR->mDWriteFactory) {
        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI",
          nullptr,
          DWRITE_FONT_WEIGHT_SEMI_BOLD,
          DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL,
          17.5f,
          L"",
          kbKeyFormat.put()));
        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI",
          nullptr,
          DWRITE_FONT_WEIGHT_SEMI_BOLD,
          DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL,
          13.0f,
          L"",
          kbSmallFormat.put()));
      }

      enum class KbTone : uint8_t { Key, Func, Active, Close };
      struct KbDrawKey {
        float weight;
        const wchar_t* enLo;
        const wchar_t* enHi;
        const wchar_t* ruLo;
        const wchar_t* ruHi;
        KbTone tone;
        bool smallFont;
      };

      const std::array<std::vector<KbDrawKey>, 5> kbRows {{
        // Row 0
        {
          {1.0f, L"1", L"!", L"1", L"!", KbTone::Key, false},
          {1.0f, L"2", L"@", L"2", L"\"", KbTone::Key, false},
          {1.0f, L"3", L"#", L"3", L"\u2116", KbTone::Key, false},
          {1.0f, L"4", L"$", L"4", L";", KbTone::Key, false},
          {1.0f, L"5", L"%", L"5", L"%", KbTone::Key, false},
          {1.0f, L"6", L"^", L"6", L":", KbTone::Key, false},
          {1.0f, L"7", L"&", L"7", L"?", KbTone::Key, false},
          {1.0f, L"8", L"*", L"8", L"*", KbTone::Key, false},
          {1.0f, L"9", L"(", L"9", L"(", KbTone::Key, false},
          {1.0f, L"0", L")", L"0", L")", KbTone::Key, false},
          {1.0f, L"-", L"_", L"-", L"_", KbTone::Key, false},
          {1.0f, L"=", L"+", L"=", L"+", KbTone::Key, false},
          {1.6f, L"\u232B", L"\u232B", L"\u232B", L"\u232B", KbTone::Func, false},
        },
        // Row 1
        {
          {1.3f, L"Tab", L"Tab", L"Tab", L"Tab", KbTone::Func, true},
          {1.0f, L"q", L"Q", L"\u0439", L"\u0419", KbTone::Key, false},
          {1.0f, L"w", L"W", L"\u0446", L"\u0426", KbTone::Key, false},
          {1.0f, L"e", L"E", L"\u0443", L"\u0423", KbTone::Key, false},
          {1.0f, L"r", L"R", L"\u043A", L"\u041A", KbTone::Key, false},
          {1.0f, L"t", L"T", L"\u0435", L"\u0415", KbTone::Key, false},
          {1.0f, L"y", L"Y", L"\u043D", L"\u041D", KbTone::Key, false},
          {1.0f, L"u", L"U", L"\u0433", L"\u0413", KbTone::Key, false},
          {1.0f, L"i", L"I", L"\u0448", L"\u0428", KbTone::Key, false},
          {1.0f, L"o", L"O", L"\u0449", L"\u0429", KbTone::Key, false},
          {1.0f, L"p", L"P", L"\u0437", L"\u0417", KbTone::Key, false},
          {1.0f, L"[", L"{", L"\u0445", L"\u0425", KbTone::Key, false},
          {1.3f, L"]", L"}", L"\u044A", L"\u042A", KbTone::Key, false},
        },
        // Row 2
        {
          {1.5f, L"Shift", L"SHIFT", L"Shift", L"SHIFT", kbShift ? KbTone::Active : KbTone::Func, true},
          {1.0f, L"a", L"A", L"\u0444", L"\u0424", KbTone::Key, false},
          {1.0f, L"s", L"S", L"\u044B", L"\u042B", KbTone::Key, false},
          {1.0f, L"d", L"D", L"\u0432", L"\u0412", KbTone::Key, false},
          {1.0f, L"f", L"F", L"\u0430", L"\u0410", KbTone::Key, false},
          {1.0f, L"g", L"G", L"\u043F", L"\u041F", KbTone::Key, false},
          {1.0f, L"h", L"H", L"\u0440", L"\u0420", KbTone::Key, false},
          {1.0f, L"j", L"J", L"\u043E", L"\u041E", KbTone::Key, false},
          {1.0f, L"k", L"K", L"\u043B", L"\u041B", KbTone::Key, false},
          {1.0f, L"l", L"L", L"\u0434", L"\u0414", KbTone::Key, false},
          {1.0f, L";", L":", L"\u0436", L"\u0416", KbTone::Key, false},
          {1.0f, L"'", L"\"", L"\u044D", L"\u042D", KbTone::Key, false},
          {1.8f, L"Enter", L"Enter", L"Enter", L"Enter", KbTone::Func, true},
        },
        // Row 3
        {
          {1.4f, L"All", L"All", L"All", L"All", KbTone::Func, true},
          {1.0f, L"z", L"Z", L"\u044F", L"\u042F", KbTone::Key, false},
          {1.0f, L"x", L"X", L"\u0447", L"\u0427", KbTone::Key, false},
          {1.0f, L"c", L"C", L"\u0441", L"\u0421", KbTone::Key, false},
          {1.0f, L"v", L"V", L"\u043C", L"\u041C", KbTone::Key, false},
          {1.0f, L"b", L"B", L"\u0438", L"\u0418", KbTone::Key, false},
          {1.0f, L"n", L"N", L"\u0442", L"\u0422", KbTone::Key, false},
          {1.0f, L"m", L"M", L"\u044C", L"\u042C", KbTone::Key, false},
          {1.0f, L",", L"<", L"\u0431", L"\u0411", KbTone::Key, false},
          {1.0f, L".", L">", L"\u044E", L"\u042E", KbTone::Key, false},
          {1.0f, L"/", L"?", L".", L",", KbTone::Key, false},
          {1.2f, L"\u2191", L"\u2191", L"\u2191", L"\u2191", KbTone::Func, false},
        },
        // Row 4
        {
          {1.35f, L"EN", L"EN", L"RU", L"RU", kbRu ? KbTone::Active : KbTone::Func, true},
          {1.0f, L"Esc", L"Esc", L"Esc", L"Esc", KbTone::Func, true},
          {1.15f, L"Copy", L"Copy", L"Copy", L"Copy", KbTone::Func, true},
          {1.15f, L"Paste", L"Paste", L"Paste", L"Paste", KbTone::Func, true},
          {3.1f, L"Space", L"Space", L"\u041F\u0440\u043E\u0431\u0435\u043B", L"\u041F\u0440\u043E\u0431\u0435\u043B", KbTone::Key, true},
          {1.15f, L"Back", L"Back", L"Back", L"Back", KbTone::Func, true},
          {1.3f, L"Focus", L"Focus", L"Focus", L"Focus", kbFocus ? KbTone::Active : KbTone::Func, true},
          {0.9f, L"\u2190", L"\u2190", L"\u2190", L"\u2190", KbTone::Func, false},
          {0.9f, L"\u2193", L"\u2193", L"\u2193", L"\u2193", KbTone::Func, false},
          {0.9f, L"\u2192", L"\u2192", L"\u2192", L"\u2192", KbTone::Func, false},
          {0.9f, L"\u00D7", L"\u00D7", L"\u00D7", L"\u00D7", KbTone::Close, false},
        },
      }};

      constexpr float padX = 0.012f;
      constexpr float gapX = 0.006f;
      constexpr float padY = 0.032f;
      constexpr float gapY = 0.022f;
      constexpr float rowH = (1.0f - 2.0f * padY - gapY * 4.0f) / 5.0f;

      for (size_t r = 0; r < kbRows.size(); ++r) {
        const float v0 = padY + static_cast<float>(r) * (rowH + gapY);
        const float v1 = v0 + rowH;
        const auto& row = kbRows[r];
        float totalW = 0.0f;
        for (const auto& k : row) {
          totalW += k.weight;
        }
        const float availW =
          1.0f - 2.0f * padX - gapX * static_cast<float>(row.size() - 1);
        float cx = padX;
        for (const auto& k : row) {
          const float u0 = cx;
          const float u1 = cx + (k.weight / totalW) * availW;
          const D2D1_RECT_F kr = D2D1::RectF(
            u0 * kw, ky + v0 * kh, u1 * kw, ky + v1 * kh);
          ID2D1SolidColorBrush* bg = btnInactiveBrush.get();
          ID2D1SolidColorBrush* stroke = btnStrokeBrush.get();
          ID2D1SolidColorBrush* fg = textLightBrush.get();
          float sw = 1.15f;
          if (k.tone == KbTone::Func) {
            bg = kbBtnBgBrush.get();
            stroke = kbBtnStrokeBrush.get();
            fg = kbBtnTextBrush.get();
            sw = 1.25f;
          } else if (k.tone == KbTone::Active) {
            bg = btnActiveBrush.get();
            stroke = goldBrush.get();
            fg = textDarkBrush.get();
            sw = 1.75f;
          } else if (k.tone == KbTone::Close) {
            bg = closeBgBrush.get();
            stroke = closeStrokeBrush.get();
            fg = closeTextBrush.get();
            sw = 1.35f;
          }
          d2d->FillRoundedRectangle(D2D1::RoundedRect(kr, 7.0f, 7.0f), bg);
          d2d->DrawRoundedRectangle(D2D1::RoundedRect(kr, 7.0f, 7.0f), stroke, sw);
          const wchar_t* lbl = kbRu
            ? (kbShift ? k.ruHi : k.ruLo)
            : (kbShift ? k.enHi : k.enLo);
          drawCenteredText(
            lbl,
            k.smallFont ? kbSmallFormat.get() : kbKeyFormat.get(),
            kr,
            fg);
          cx = u1 + gapX;
        }
      }
    }

    // [0..768] x [gy+360..gy+680]: Interactive 3D VR Tabs Manager (My Tabs / + Window / + Web)
    {
      const float ty = gy + 360.0f;
      constexpr float tw = 768.0f;
      constexpr float th = 320.0f;

      auto utf8ToWide = [](std::string_view s) -> std::wstring {
        if (s.empty()) {
          return {};
        }
        const int needed = MultiByteToWideChar(
          CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (needed <= 0) {
          return {};
        }
        std::wstring out(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(
          CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
        return out;
      };
      auto truncateWide = [](std::wstring s, size_t maxChars) -> std::wstring {
        if (s.size() <= maxChars) {
          return s;
        }
        if (maxChars <= 1) {
          return L"\u2026";
        }
        s.resize(maxChars - 1);
        s.push_back(L'\u2026');
        return s;
      };

      winrt::com_ptr<IDWriteTextFormat> tmHeaderFormat;
      winrt::com_ptr<IDWriteTextFormat> tmRowFormat;
      winrt::com_ptr<IDWriteTextFormat> tmSmallCenterFormat;
      winrt::com_ptr<IDWriteTextFormat> tmPresetTitleFormat;
      if (mDXR && mDXR->mDWriteFactory) {
        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL, 15.0f, L"en-us", tmHeaderFormat.put()));
        tmHeaderFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tmHeaderFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL, 14.5f, L"en-us", tmRowFormat.put()));
        tmRowFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        tmRowFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tmRowFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"en-us", tmSmallCenterFormat.put()));
        tmSmallCenterFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tmSmallCenterFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        check_hresult(mDXR->mDWriteFactory->CreateTextFormat(
          L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
          DWRITE_FONT_STRETCH_NORMAL, 16.5f, L"en-us", tmPresetTitleFormat.put()));
        tmPresetTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tmPresetTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }

      winrt::com_ptr<ID2D1SolidColorBrush> tmCardActiveBrush;
      winrt::com_ptr<ID2D1SolidColorBrush> tmDeleteConfirmBgBrush;
      winrt::com_ptr<ID2D1SolidColorBrush> tmDisabledBgBrush;
      winrt::com_ptr<ID2D1SolidColorBrush> tmUrlBgBrush;
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.245f, 0.185f, 0.065f, 0.96f), tmCardActiveBrush.put()));
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.780f, 0.120f, 0.180f, 0.98f), tmDeleteConfirmBgBrush.put()));
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.095f, 0.115f, 0.155f, 0.55f), tmDisabledBgBrush.put()));
      check_hresult(d2d->CreateSolidColorBrush(
        D2D1::ColorF(0.035f, 0.055f, 0.095f, 0.98f), tmUrlBgBrush.put()));

      auto drawLeftText = [&](
                            const std::wstring& txt,
                            IDWriteTextFormat* fmt,
                            const D2D1_RECT_F& rect,
                            ID2D1Brush* brush) {
        if (!fmt || txt.empty()) {
          return;
        }
        const D2D1_RECT_F padded = D2D1::RectF(
          rect.left + 12.0f, rect.top, rect.right - 10.0f, rect.bottom);
        d2d->DrawText(
          txt.c_str(), static_cast<UINT32>(txt.size()), fmt, padded, brush);
      };

      // Panel shell
      d2d->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(2.0f, ty + 2.0f, tw - 2.0f, ty + th - 2.0f), 14.0f, 14.0f),
        dockBgBrush.get());
      d2d->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(2.0f, ty + 2.0f, tw - 2.0f, ty + th - 2.0f), 14.0f, 14.0f),
        tabMenu.mForNewWindow ? spawnStrokeBrush.get() : tabsBtnStrokeBrush.get(),
        2.0f);

      const auto tabsList = mKneeboard->GetTabsList();
      const auto allTabs = tabsList ? tabsList->GetTabs() : std::vector<std::shared_ptr<ITab>> {};

      // Header bar [v: 0.02..0.16]
      struct TmHeaderBtn {
        float u0;
        float u1;
        bool active;
        bool isClose;
        uint8_t accent; // 0=amber, 1=cyan, 2=emerald
        std::wstring label;
      };
      const std::wstring firstHeaderLabel = tabMenu.mForNewWindow
        ? std::format(L"+ Win: Tabs ({})", allTabs.size())
        : std::format(L"My Tabs ({})", allTabs.size());
      const std::array<TmHeaderBtn, 4> hdrBtns {{
        {0.02f, 0.28f, tabMenu.mMode == 0u, false, static_cast<uint8_t>(tabMenu.mForNewWindow ? 2u : 0u), firstHeaderLabel},
        {0.295f, 0.565f, tabMenu.mMode == 1u, false, uint8_t {1}, L"+ Window"},
        {0.58f, 0.84f, tabMenu.mMode == 2u, false, uint8_t {2}, L"+ Web"},
        {0.86f, 0.98f, false, true, uint8_t {0}, L"\u00D7"},
      }};
      for (const auto& hb : hdrBtns) {
        const D2D1_RECT_F r = D2D1::RectF(
          hb.u0 * tw, ty + 0.02f * th, hb.u1 * tw, ty + 0.16f * th);
        ID2D1SolidColorBrush* bg = btnInactiveBrush.get();
        ID2D1SolidColorBrush* stroke = btnStrokeBrush.get();
        ID2D1SolidColorBrush* fg = textLightBrush.get();
        float sw = 1.25f;
        if (hb.isClose) {
          bg = closeBgBrush.get();
          stroke = closeStrokeBrush.get();
          fg = closeTextBrush.get();
          sw = 1.5f;
        } else if (hb.active) {
          if (hb.accent == 1u) {
            bg = kbBtnBgBrush.get();
            stroke = kbBtnStrokeBrush.get();
            fg = kbBtnTextBrush.get();
          } else if (hb.accent == 2u) {
            bg = spawnBgBrush.get();
            stroke = spawnStrokeBrush.get();
            fg = spawnTextBrush.get();
          } else {
            bg = btnActiveBrush.get();
            stroke = goldBrush.get();
            fg = textDarkBrush.get();
          }
          sw = 2.0f;
        }
        d2d->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f, 8.0f), bg);
        d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, 8.0f, 8.0f), stroke, sw);
        drawCenteredText(
          hb.label, hb.isClose ? symFormat.get() : tmHeaderFormat.get(), r, fg);
      }

      constexpr size_t kRowsPerPage = 5;

      if (tabMenu.mMode == 0u) {
        // Resolve currently active tab ID on the targeted overlay view
        ITab::RuntimeID activeTabId {};
        for (const auto& info : renderInfos) {
          if (
            info.mView
            && ((tabMenu.mTargetLayerID != 0
                 && info.mView->GetRuntimeID().GetTemporaryValue() == tabMenu.mTargetLayerID)
                || (tabMenu.mTargetLayerID == 0 && info.mIsActiveForInput))) {
            if (const auto cur = info.mView->GetCurrentTab().lock()) {
              activeTabId = cur->GetRuntimeID();
            }
            break;
          }
        }
        const size_t totalPages = (std::max)(
          size_t {1}, (allTabs.size() + kRowsPerPage - 1) / kRowsPerPage);
        const size_t curPage = (std::min)(tabMenu.mPage, totalPages - 1);
        const bool canDelete = allTabs.size() > 1;

        for (size_t r = 0; r < kRowsPerPage; ++r) {
          const size_t idx = curPage * kRowsPerPage + r;
          if (idx >= allTabs.size()) {
            break;
          }
          const auto& tab = allTabs.at(idx);
          const float rv0 = 0.19f + static_cast<float>(r) * 0.13f;
          const float rv1 = rv0 + 0.114f;
          const bool isActiveTab = tab && tab->GetRuntimeID() == activeTabId;
          const bool isConfirmDel =
            tabMenu.mPendingDeleteTabIndex && *tabMenu.mPendingDeleteTabIndex == idx;

          std::wstring badge = L"[TAB] ";
          if (std::dynamic_pointer_cast<WindowCaptureTab>(tab)) {
            badge = L"[WIN] ";
          } else if (std::dynamic_pointer_cast<BrowserTab>(tab)) {
            badge = L"[WEB] ";
          }
          const std::wstring prefix = isActiveTab ? (L"\u25CF " + badge) : badge;
          const std::wstring title = truncateWide(
            prefix + utf8ToWide(tab ? tab->GetTitle() : ""), 52);

          const D2D1_RECT_F rowRect = D2D1::RectF(
            0.02f * tw, ty + rv0 * th, 0.835f * tw, ty + rv1 * th);
          d2d->FillRoundedRectangle(
            D2D1::RoundedRect(rowRect, 8.0f, 8.0f),
            isActiveTab ? tmCardActiveBrush.get() : btnInactiveBrush.get());
          d2d->DrawRoundedRectangle(
            D2D1::RoundedRect(rowRect, 8.0f, 8.0f),
            isActiveTab ? goldBrush.get() : btnStrokeBrush.get(),
            isActiveTab ? 2.0f : 1.15f);
          drawLeftText(
            title,
            tmRowFormat.get(),
            rowRect,
            isActiveTab ? goldBrush.get() : textLightBrush.get());

          const D2D1_RECT_F delRect = D2D1::RectF(
            0.85f * tw, ty + rv0 * th, 0.98f * tw, ty + rv1 * th);
          ID2D1SolidColorBrush* delBg = !canDelete
            ? tmDisabledBgBrush.get()
            : (isConfirmDel ? tmDeleteConfirmBgBrush.get() : closeBgBrush.get());
          ID2D1SolidColorBrush* delStroke = !canDelete
            ? btnStrokeBrush.get()
            : closeStrokeBrush.get();
          ID2D1SolidColorBrush* delFg = !canDelete
            ? textMutedBrush.get()
            : (isConfirmDel ? textLightBrush.get() : closeTextBrush.get());
          d2d->FillRoundedRectangle(D2D1::RoundedRect(delRect, 8.0f, 8.0f), delBg);
          d2d->DrawRoundedRectangle(
            D2D1::RoundedRect(delRect, 8.0f, 8.0f), delStroke, isConfirmDel ? 2.0f : 1.25f);
          drawCenteredText(
            isConfirmDel ? L"Sure?" : L"\u00D7",
            isConfirmDel ? tmSmallCenterFormat.get() : symFormat.get(),
            delRect,
            delFg);
        }

        // Footer [v: 0.86..0.97]
        const D2D1_RECT_F prevRect = D2D1::RectF(
          0.02f * tw, ty + 0.86f * th, 0.24f * tw, ty + 0.97f * th);
        const D2D1_RECT_F statusRect = D2D1::RectF(
          0.25f * tw, ty + 0.86f * th, 0.75f * tw, ty + 0.97f * th);
        const D2D1_RECT_F nextRect = D2D1::RectF(
          0.76f * tw, ty + 0.86f * th, 0.98f * tw, ty + 0.97f * th);
        const bool hasPrev = curPage > 0;
        const bool hasNext = (curPage + 1) < totalPages;
        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(prevRect, 7.0f, 7.0f),
          hasPrev ? btnInactiveBrush.get() : tmDisabledBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(prevRect, 7.0f, 7.0f), btnStrokeBrush.get(), 1.15f);
        drawCenteredText(
          L"\u25C0 Prev", tmSmallCenterFormat.get(), prevRect,
          hasPrev ? textLightBrush.get() : textMutedBrush.get());

        drawCenteredText(
          tabMenu.mForNewWindow
            ? std::format(L"Page {} / {}  \u2022  Pick tab for new window", curPage + 1, totalPages)
            : std::format(L"Page {} / {}  \u2022  Tap tab to switch", curPage + 1, totalPages),
          tmSmallCenterFormat.get(),
          statusRect,
          textMutedBrush.get());

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(nextRect, 7.0f, 7.0f),
          hasNext ? btnInactiveBrush.get() : tmDisabledBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(nextRect, 7.0f, 7.0f), btnStrokeBrush.get(), 1.15f);
        drawCenteredText(
          L"Next \u25B6", tmSmallCenterFormat.get(), nextRect,
          hasNext ? textLightBrush.get() : textMutedBrush.get());
      } else if (tabMenu.mMode == 1u) {
        const auto& wins = tabMenu.mCachedWindows;
        const size_t totalPages = (std::max)(
          size_t {1}, (wins.size() + kRowsPerPage - 1) / kRowsPerPage);
        const size_t curPage = (std::min)(tabMenu.mPage, totalPages - 1);

        if (wins.empty()) {
          const D2D1_RECT_F emptyRect = D2D1::RectF(
            0.04f * tw, ty + 0.35f * th, 0.96f * tw, ty + 0.65f * th);
          drawCenteredText(
            L"No capturable desktop windows found \u2014 tap Refresh",
            tmHeaderFormat.get(),
            emptyRect,
            textMutedBrush.get());
        } else {
          for (size_t r = 0; r < kRowsPerPage; ++r) {
            const size_t idx = curPage * kRowsPerPage + r;
            if (idx >= wins.size()) {
              break;
            }
            const auto& w = wins.at(idx);
            const float rv0 = 0.19f + static_cast<float>(r) * 0.13f;
            const float rv1 = rv0 + 0.114f;
            const D2D1_RECT_F rowRect = D2D1::RectF(
              0.02f * tw, ty + rv0 * th, 0.98f * tw, ty + rv1 * th);
            d2d->FillRoundedRectangle(
              D2D1::RoundedRect(rowRect, 8.0f, 8.0f), btnInactiveBrush.get());
            d2d->DrawRoundedRectangle(
              D2D1::RoundedRect(rowRect, 8.0f, 8.0f), kbBtnStrokeBrush.get(), 1.25f);
            const std::wstring label = truncateWide(
              L"[" + utf8ToWide(w.mExeName) + L"] " + utf8ToWide(w.mTitle), 62);
            drawLeftText(label, tmRowFormat.get(), rowRect, textLightBrush.get());
          }
        }

        const D2D1_RECT_F prevRect = D2D1::RectF(
          0.02f * tw, ty + 0.86f * th, 0.24f * tw, ty + 0.97f * th);
        const D2D1_RECT_F refRect = D2D1::RectF(
          0.26f * tw, ty + 0.86f * th, 0.52f * tw, ty + 0.97f * th);
        const D2D1_RECT_F pageRect = D2D1::RectF(
          0.53f * tw, ty + 0.86f * th, 0.75f * tw, ty + 0.97f * th);
        const D2D1_RECT_F nextRect = D2D1::RectF(
          0.76f * tw, ty + 0.86f * th, 0.98f * tw, ty + 0.97f * th);
        const bool hasPrev = curPage > 0;
        const bool hasNext = (curPage + 1) < totalPages;
        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(prevRect, 7.0f, 7.0f),
          hasPrev ? btnInactiveBrush.get() : tmDisabledBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(prevRect, 7.0f, 7.0f), btnStrokeBrush.get(), 1.15f);
        drawCenteredText(
          L"\u25C0 Prev", tmSmallCenterFormat.get(), prevRect,
          hasPrev ? textLightBrush.get() : textMutedBrush.get());

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(refRect, 7.0f, 7.0f), kbBtnBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(refRect, 7.0f, 7.0f), kbBtnStrokeBrush.get(), 1.35f);
        drawCenteredText(
          L"\u21BB Refresh", tmSmallCenterFormat.get(), refRect, kbBtnTextBrush.get());

        drawCenteredText(
          std::format(L"{} / {} ({})", curPage + 1, totalPages, wins.size()),
          tmSmallCenterFormat.get(),
          pageRect,
          textMutedBrush.get());

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(nextRect, 7.0f, 7.0f),
          hasNext ? btnInactiveBrush.get() : tmDisabledBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(nextRect, 7.0f, 7.0f), btnStrokeBrush.get(), 1.15f);
        drawCenteredText(
          L"Next \u25B6", tmSmallCenterFormat.get(), nextRect,
          hasNext ? textLightBrush.get() : textMutedBrush.get());
      } else {
        // Mode 2: + Web (URL bar + KB + Go+ + 6 preset tiles)
        const D2D1_RECT_F urlRect = D2D1::RectF(
          0.02f * tw, ty + 0.20f * th, 0.72f * tw, ty + 0.35f * th);
        const D2D1_RECT_F kbToggleRect = D2D1::RectF(
          0.735f * tw, ty + 0.20f * th, 0.845f * tw, ty + 0.35f * th);
        const D2D1_RECT_F goRect = D2D1::RectF(
          0.86f * tw, ty + 0.20f * th, 0.98f * tw, ty + 0.35f * th);

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(urlRect, 8.0f, 8.0f), tmUrlBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(urlRect, 8.0f, 8.0f), kbBtnStrokeBrush.get(), 1.75f);
        const std::wstring urlDisplay = truncateWide(
          utf8ToWide(tabMenu.mWebUrl) + L"|", 48);
        drawLeftText(urlDisplay, tmRowFormat.get(), urlRect, kbBtnTextBrush.get());

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(kbToggleRect, 8.0f, 8.0f), kbBtnBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(kbToggleRect, 8.0f, 8.0f), kbBtnStrokeBrush.get(), 1.5f);
        drawCenteredText(L"KB", tmHeaderFormat.get(), kbToggleRect, kbBtnTextBrush.get());

        d2d->FillRoundedRectangle(
          D2D1::RoundedRect(goRect, 8.0f, 8.0f), spawnBgBrush.get());
        d2d->DrawRoundedRectangle(
          D2D1::RoundedRect(goRect, 8.0f, 8.0f), spawnStrokeBrush.get(), 1.75f);
        drawCenteredText(L"Go +", tmHeaderFormat.get(), goRect, spawnTextBrush.get());

        struct WebPresetTile {
          const wchar_t* title;
          const wchar_t* host;
        };
        static constexpr std::array<WebPresetTile, 6> kPresetTiles {{
          {L"Google", L"google.com"},
          {L"YouTube", L"youtube.com"},
          {L"Twitch", L"twitch.tv"},
          {L"Discord", L"discord.com/app"},
          {L"Telegram", L"web.telegram.org"},
          {L"Wikipedia", L"wikipedia.org"},
        }};
        static constexpr std::array<std::pair<float, float>, 2> kPresetRows {{
          {0.40f, 0.64f},
          {0.68f, 0.92f},
        }};
        static constexpr std::array<std::pair<float, float>, 3> kPresetCols {{
          {0.02f, 0.325f},
          {0.345f, 0.655f},
          {0.675f, 0.98f},
        }};
        for (size_t presetRow = 0; presetRow < kPresetRows.size(); ++presetRow) {
          for (size_t presetCol = 0; presetCol < kPresetCols.size(); ++presetCol) {
            const auto& tile = kPresetTiles[presetRow * 3 + presetCol];
            const float x0 = kPresetCols[presetCol].first * tw;
            const float x1 = kPresetCols[presetCol].second * tw;
            const float y0 = ty + kPresetRows[presetRow].first * th;
            const float y1 = ty + kPresetRows[presetRow].second * th;
            const D2D1_RECT_F card = D2D1::RectF(x0, y0, x1, y1);
            d2d->FillRoundedRectangle(
              D2D1::RoundedRect(card, 10.0f, 10.0f), btnInactiveBrush.get());
            d2d->DrawRoundedRectangle(
              D2D1::RoundedRect(card, 10.0f, 10.0f), spawnStrokeBrush.get(), 1.35f);
            const D2D1_RECT_F tRect = D2D1::RectF(x0, y0 + 10.0f, x1, y0 + 42.0f);
            const D2D1_RECT_F hRect = D2D1::RectF(x0, y0 + 42.0f, x1, y1 - 8.0f);
            drawCenteredText(
              tile.title, tmPresetTitleFormat.get(), tRect, textLightBrush.get());
            drawCenteredText(
              tile.host, tmSmallCenterFormat.get(), hRect, textMutedBrush.get());
          }
        }
      }
    }
  } catch (const winrt::hresult_error& e) {
    dprint.Warning(
      "InterprocessRenderer gizmo strip D2D error: {:#010x}",
      static_cast<uint32_t>(e.code().value));
  } catch (const std::exception& e) {
    dprint.Warning("InterprocessRenderer gizmo strip error: {}", e.what());
  } catch (...) {
    dprint.Warning("InterprocessRenderer gizmo strip unknown error");
  }
  this->SubmitFrame(shmLayers, inputLayerID);
}

}// namespace VDXROVR
