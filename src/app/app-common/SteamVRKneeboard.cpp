// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include <VDXROVR/D3D11.hpp>
#include <VDXROVR/DXResources.hpp>
#include <VDXROVR/EnumerateProcesses.hpp>
#include <VDXROVR/RayIntersectsRect.hpp>
#include <VDXROVR/SHM.hpp>
#include <VDXROVR/SHM/ActiveConsumers.hpp>
#include <VDXROVR/SteamVRKneeboard.hpp>

#include <VDXROVR/config.hpp>
#include <VDXROVR/dprint.hpp>
#include <VDXROVR/hresult.hpp>
#include <VDXROVR/task/resume_after.hpp>

#include <shims/winrt/base.h>

#include <d3d11.h>

#include <directxtk/SimpleMath.h>
#include <felly/numeric_cast.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <source_location>
#include <string_view>
#include <thread>

#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <openvr.h>

using namespace DirectX::SimpleMath;

namespace VDXROVR {

SteamVRKneeboard::SteamVRKneeboard()
  : mSHM(SHM::ConsumerKind::OpenVR, mDXR.mD3D11Device.get()) {
  VDXROVR_TraceLoggingScope("SteamVRKneeboard::SteamVRKneeboard()");
  auto d3d = mDXR.mD3D11Device.get();
  {
    DXGI_ADAPTER_DESC desc;
    mDXR.mDXGIAdapter->GetDesc(&desc);
    dprint(
      L"SteamVR client running on adapter '{}' (LUID {:#x})",
      desc.Description,
      mDXR.mAdapterLUID);
  }

  winrt::check_hresult(
    d3d->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(mFence.put())));

  D3D11_TEXTURE2D_DESC desc {
    .Width = MaxViewRenderSize.mWidth,
    .Height = MaxViewRenderSize.mHeight,
    .MipLevels = 1,
    .ArraySize = 1,
    .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
    .SampleDesc = {1, 0},
    .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
  };
  check_hresult(d3d->CreateTexture2D(&desc, nullptr, mBufferTexture.put()));

  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
  for (uint8_t i = 0; i < MaxViewCount; ++i) {
    auto& layer = mLayers.at(i);
    check_hresult(
      d3d->CreateTexture2D(&desc, nullptr, layer.mOpenVRTexture.put()));
    check_hresult(layer.mOpenVRTexture.as<IDXGIResource>()->GetSharedHandle(
      &layer.mSharedHandle));
  }

  D3D11_RENDER_TARGET_VIEW_DESC rtvd {
    .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
    .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
    .Texture2D = {.MipSlice = 0},
  };
  check_hresult(d3d->CreateRenderTargetView(
    mBufferTexture.get(), &rtvd, mRenderTargetView.put()));

  D3D11_TEXTURE2D_DESC beamDesc {
    .Width = 32,
    .Height = 32,
    .MipLevels = 1,
    .ArraySize = 1,
    .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
    .SampleDesc = {1, 0},
    .BindFlags = D3D11_BIND_SHADER_RESOURCE,
    .MiscFlags = D3D11_RESOURCE_MISC_SHARED,
  };
  check_hresult(d3d->CreateTexture2D(&beamDesc, nullptr, mBeamTexture.put()));
  check_hresult(
    mBeamTexture.as<IDXGIResource>()->GetSharedHandle(&mBeamSharedHandle));

  mSpriteBatch = std::make_unique<D3D11::SpriteBatch>(d3d);
}

SteamVRKneeboard::~SteamVRKneeboard() {
  VDXROVR_TraceLoggingScope("SteamVRKneeboard::~SteamVRKneeboard()");
  this->Reset();
}

void SteamVRKneeboard::Reset() {
  VDXROVR_TraceLoggingScope("SteamVRKneeboard::Reset()");
  if (!mIVRSystem) {
    return;
  }

  dprint(__FUNCTION__);

  vr::VR_Shutdown();
  mIVRSystem = {};
  mIVROverlay = {};
  mBeamVisible = false;
  mBeamOverlay = {};
  for (auto& gizmo: mChevronOverlays) {
    gizmo.mVisible = false;
    gizmo.mOverlay = {};
  }
  for (auto& gizmo: mDockOverlays) {
    gizmo.mVisible = false;
    gizmo.mOverlay = {};
  }
  mTabsMenuOverlay.mVisible = false;
  mTabsMenuOverlay.mOverlay = {};
  mKeyboardOverlay.mVisible = false;
  mKeyboardOverlay.mOverlay = {};
  for (auto& layer: mLayers) {
    layer.mVisible = false;
    layer.mOverlay = {};
  }
}

static bool overlay_check(
  vr::EVROverlayError err,
  const char* method,
  const std::source_location& caller = std::source_location::current()) {
  if (err == vr::VROverlayError_None) {
    return true;
  }
  dprint(
    "OpenVR error in IVROverlay::{}: {} @ {}",
    method,
    vr::VROverlay()->GetOverlayErrorNameFromEnum(err),
    caller);
  return false;
}

#define OVERLAY_CHECK(method, ...) \
  if (!overlay_check(mIVROverlay->method(__VA_ARGS__), #method)) { \
    this->Reset(); \
    return; \
  }

bool SteamVRKneeboard::InitializeOpenVR() {
  if (mIVRSystem && mIVROverlay) {
    return true;
  }
  dprint(__FUNCTION__);

  vr::EVRInitError err {};
  if (!mIVRSystem) {
    mIVRSystem = vr::VR_Init(&err, vr::VRApplication_Background);
    if (!mIVRSystem) {
      dprint("Failed to get an OpenVR IVRSystem: {}", static_cast<int>(err));
      return false;
    }

    dprint("Initialized OpenVR, runtime v{}", mIVRSystem->GetRuntimeVersion());

    uint64_t luid {};
    mIVRSystem->GetOutputDevice(&luid, vr::ETextureType::TextureType_DirectX);
    winrt::com_ptr<IDXGIAdapter> adapter;
    winrt::check_hresult(mDXR.mDXGIFactory->EnumAdapterByLuid(
      std::bit_cast<LUID>(luid), IID_PPV_ARGS(adapter.put())));
    DXGI_ADAPTER_DESC desc;
    winrt::check_hresult(adapter->GetDesc(&desc));

    dprint(
      L"OpenVR requested adapter '{}' (LUID {:#x})", desc.Description, luid);
    if (luid != mDXR.mAdapterLUID) {
      dprint.Warning(
        "SteamVR adapter {:#x} != VDXROVR adapter {:#x}", luid, mDXR.mAdapterLUID);
    }
  }

  if (!mIVROverlay) {
    mIVROverlay = vr::VROverlay();
    if (!mIVROverlay) {
      dprint("Failed to get an OpenVR IVROverlay");
      return false;
    }
    dprint("Initialized OpenVR overlay system");
  }

  return true;
}

float SteamVRKneeboard::GetDisplayTime() {
  return 0.0f;// FIXME
}

static bool IsOtherVRActive() {
  const auto now = SHM::ActiveConsumers::Clock::now();
  const auto interval = std::chrono::milliseconds(500);
  const auto consumers = SHM::ActiveConsumers::Get();
  return (now - consumers.VRExceptSteam()) <= interval;
}

void SteamVRKneeboard::Tick() {
  VDXROVR_TraceLoggingScope("SteamVRKneeboard::Tick()");
  vr::VREvent_t event;
  for (const auto& layerState: mLayers) {
    if (!layerState.mOverlay) {
      continue;
    }
    while (mIVROverlay->PollNextOverlayEvent(
      layerState.mOverlay, &event, sizeof(event))) {
      if (event.eventType == vr::VREvent_Quit) {
        dprint("OpenVR shutting down, detaching");
        this->Reset();
        return;
      }
    }
  }

  mFrameCounter++;
  if (!mSHM) {
    this->ResetManipulationForSessionReconnect();
    this->HideAllOverlays();
    return;
  }

  if (IsOtherVRActive()) {
    this->HideAllOverlays();
    return;
  }

  const auto frame = mSHM.MaybeGetMapped();
  if (!frame) {
    this->HideAllOverlays();
    return;
  }

  const auto displayTime = this->GetDisplayTime();
  const auto maybeHMDPose = this->GetHMDPose(displayTime);
  if (!maybeHMDPose) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const float dt = mLastFrameTime
    ? std::chrono::duration<float>(now - *mLastFrameTime).count()
    : 0.016f;
  mLastFrameTime = now;
  const auto hmdPose = *maybeHMDPose;
  const auto effectiveVR = this->GetEffectiveVRSettings(frame->mConfig.mVR);
  SHM::Config effectiveConfig = frame->mConfig;
  effectiveConfig.mVR = effectiveVR;

  const std::array<std::optional<Pose>, 2> handMountPoses {
    this->GetHandMountPose(VRFollowMode::LeftHand, displayTime),
    this->GetHandMountPose(VRFollowMode::RightHand, displayTime),
  };
  const uint8_t preferredHand = effectiveVR.mHeadFollow.mPinnedHand == 1 ? 0 : 1;
  const auto controllerInputs =
    this->PollControllerInputs(preferredHand, displayTime);
  this->UpdateControllerManipulation(
    effectiveConfig,
    frame->mLayers,
    hmdPose,
    handMountPoses,
    controllerInputs,
    dt);
  effectiveConfig.mVR = this->GetEffectiveVRSettings(frame->mConfig.mVR);
  const auto vrLayers = this->GetLayers(
    effectiveConfig, frame->mLayers, hmdPose, dt, handMountPoses);

  auto ctx = mDXR.mD3D11ImmediateContext.get();
  std::vector<size_t> activeLayers;

  const auto baseTint = frame->mConfig.mTint;

  for (size_t layerIndex = 0; layerIndex < vrLayers.size(); ++layerIndex) {
    this->InitializeLayer(layerIndex);
    const auto [layer, renderParams] = vrLayers.at(layerIndex);
    auto& layerState = mLayers.at(layerIndex);

    activeLayers.push_back(layerIndex);

    // Copy the texture as for interoperability with other systems
    // (e.g. DirectX12) we use SHARED_NTHANDLE, but SteamVR doesn't
    // support that - so we need to use a second texture with different
    // sharing parameters.
    //
    // Also lets us apply opacity here, rather than needing another
    // OpenVR call

    // non-atomic paint to buffer...
    ctx->ClearRenderTargetView(
      mRenderTargetView.get(), DirectX::Colors::Transparent);

    const DirectX::XMVECTORF32 layerTint {
      baseTint[0] * renderParams.mKneeboardOpacity,
      baseTint[1] * renderParams.mKneeboardOpacity,
      baseTint[2] * renderParams.mKneeboardOpacity,
      baseTint[3] * renderParams.mKneeboardOpacity,
    };

    const auto& imageSize = layer->mVR.mLocationOnTexture.mSize;
    mSpriteBatch->Begin(mRenderTargetView.get(), MaxViewRenderSize);
    mSpriteBatch->Draw(
      frame->mShaderResourceView,
      layer->mVR.mLocationOnTexture,
      {
        {0, 0},
        layer->mVR.mLocationOnTexture.mSize,
      },
      layerTint);
    const auto& visuals = this->GetManipulationVisuals();
    const bool hasGizmoStrip =
      frame->mConfig.mTextureSize.mWidth >= 768
      && frame->mConfig.mTextureSize.mHeight > 680;
    const bool isTargetLayer =
      layer->mLayerID == visuals.mTargetLayerID
      || (visuals.mTargetLayerID == 0
          && (vrLayers.size() == 1
              || layer->mLayerID == frame->mConfig.mGlobalInputLayerID));
    if (hasGizmoStrip && (visuals.mEditModeActive || visuals.mContentPointerActive) && isTargetLayer) {
      const uint32_t gizmoY = frame->mConfig.mTextureSize.mHeight - 680u;
      const PixelRect gizmoReticleSrc {{32u, gizmoY}, {32u, 32u}};
      const PixelRect gizmoAmberSrc {{64u, gizmoY}, {32u, 32u}};
      const PixelRect gizmoGoldSrc {{96u, gizmoY}, {32u, 32u}};
      const uint32_t minDim = (std::min)(imageSize.mWidth, imageSize.mHeight);
      const uint32_t borderT = std::clamp(minDim / 110u, 3u, 8u);
      const DirectX::XMVECTORF32 gizmoTint {
        baseTint[0], baseTint[1], baseTint[2], baseTint[3]};

      if (visuals.mEditModeActive && visuals.mTargetLayerID != 0) {
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoAmberSrc,
          {{0u, 0u}, {imageSize.mWidth, borderT}},
          gizmoTint);
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoAmberSrc,
          {{0u, imageSize.mHeight - borderT}, {imageSize.mWidth, borderT}},
          gizmoTint);
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoAmberSrc,
          {{0u, 0u}, {borderT, imageSize.mHeight}},
          gizmoTint);
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoAmberSrc,
          {{imageSize.mWidth - borderT, 0u}, {borderT, imageSize.mHeight}},
          gizmoTint);
      }
      if (visuals.mEditModeActive && visuals.mHoveredCorner != EditCorner::None) {
        const uint32_t cSize = std::clamp(minDim / 20u, 18u, 38u);
        const uint32_t cx =
          (visuals.mHoveredCorner == EditCorner::NE
           || visuals.mHoveredCorner == EditCorner::SE)
          ? (imageSize.mWidth > cSize ? imageSize.mWidth - cSize : 0u)
          : 0u;
        const uint32_t cy =
          (visuals.mHoveredCorner == EditCorner::SW
           || visuals.mHoveredCorner == EditCorner::SE)
          ? (imageSize.mHeight > cSize ? imageSize.mHeight - cSize : 0u)
          : 0u;
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoGoldSrc,
          {{cx, cy}, {cSize, cSize}},
          gizmoTint);
      }
      if (visuals.mHasHitOnBoard) {
        const uint32_t rad = std::clamp(minDim / 36u, 10u, 22u);
        const uint32_t diam = rad * 2u;
        const uint32_t rawX = static_cast<uint32_t>(
          std::clamp(visuals.mHitLocalU, 0.0f, 1.0f) * imageSize.mWidth);
        const uint32_t rawY = static_cast<uint32_t>(
          std::clamp(visuals.mHitLocalV, 0.0f, 1.0f) * imageSize.mHeight);
        const uint32_t rx = std::clamp(
          rawX > rad ? (rawX - rad) : 0u,
          0u,
          imageSize.mWidth > diam ? (imageSize.mWidth - diam) : 0u);
        const uint32_t ry = std::clamp(
          rawY > rad ? (rawY - rad) : 0u,
          0u,
          imageSize.mHeight > diam ? (imageSize.mHeight - diam) : 0u);
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoReticleSrc,
          {{rx, ry}, {diam, diam}},
          gizmoTint);
      }
    }
    mSpriteBatch->End();

    // ... then atomic copy to OpenVR texture
    const D3D11_BOX sourceBox {
      0,
      0,
      0,
      imageSize.mWidth,
      imageSize.mHeight,
      1,
    };
    ctx->CopySubresourceRegion(
      layerState.mOpenVRTexture.get(),
      0,
      0,
      0,
      0,
      mBufferTexture.get(),
      0,
      &sourceBox);

    layerState.mFenceValue = ++mFenceValue;
    winrt::check_hresult(ctx->Signal(mFence.get(), layerState.mFenceValue));
  }

  for (const auto& layerIndex: activeLayers) {
    const auto& [layer, renderParams] = vrLayers.at(layerIndex);
    auto& layerState = mLayers.at(layerIndex);

    // SteamVR has no synchronization support, so an explicit CPU/GPU sync is
    // needed.
    //
    // If you remove this, test that SteamVR updates when changing tabs/pages
    // when there are not regular page dirty events. For example:
    // - disable/hide the clock/footer
    // - remove any window capture or browser tabs
    winrt::check_hresult(mFence->SetEventOnCompletion(
      layerState.mFenceValue, mGPUFlushEvent.get()));
    {
      VDXROVR_TraceLoggingScopedActivity(
        waitActivity, "SteamVRKneeboard::Tick()/WaitForSingleObject");
      const auto result = WaitForSingleObject(mGPUFlushEvent.get(), INFINITE);
      if (result != WAIT_OBJECT_0) {
        const auto error = GetLastError();
        TraceLoggingWriteStop(
          waitActivity,
          "SteamVRKneeboard::Tick()/WaitForSingleObject",
          TraceLoggingValue(result, "Result"),
          TraceLoggingValue(error, "Error"));
        waitActivity.CancelAutoStop();
        VDXROVR_BREAK;
      }
    }

    OVERLAY_CHECK(
      SetOverlayWidthInMeters,
      layerState.mOverlay,
      renderParams.mKneeboardSize.x);

    // Transpose to fit OpenVR's in-memory layout
    // clang-format off
    const auto transform = (
      Matrix::CreateFromQuaternion(renderParams.mKneeboardPose.mOrientation)
      * Matrix::CreateTranslation(renderParams.mKneeboardPose.mPosition)
    ).Transpose();
    // clang-format on

    OVERLAY_CHECK(
      SetOverlayTransformAbsolute,
      layerState.mOverlay,
      vr::TrackingUniverseStanding,
      reinterpret_cast<const vr::HmdMatrix34_t*>(&transform));

    const auto& imageSize = layer->mVR.mLocationOnTexture.mSize;
    vr::VRTextureBounds_t textureBounds {
      0.0f,
      0.0f,
      static_cast<float>(imageSize.mWidth) / MaxViewRenderSize.mWidth,
      static_cast<float>(imageSize.mHeight) / MaxViewRenderSize.mHeight,
    };

    OVERLAY_CHECK(SetOverlayTextureBounds, layerState.mOverlay, &textureBounds);
  }
  for (uint8_t i = 0; i < MaxViewCount; ++i) {
    if (!mLayers.at(i).mOverlay) {
      continue;
    }
    auto& visible = mLayers.at(i).mVisible;
    if (i >= vrLayers.size()) {
      if (visible) {
        OVERLAY_CHECK(HideOverlay, mLayers.at(i).mOverlay);
        visible = false;
      }
      continue;
    }

    const auto enabled = frame->mLayers.at(i).mVREnabled;
    if (visible && !enabled) {
      OVERLAY_CHECK(HideOverlay, mLayers.at(i).mOverlay);
      visible = false;
      continue;
    }

    if (enabled && !visible) {
      OVERLAY_CHECK(ShowOverlay, mLayers.at(i).mOverlay);
      visible = true;
      continue;
    }
  }

  const auto& visuals = this->GetManipulationVisuals();
  const bool hasGizmoStrip =
    frame->mConfig.mTextureSize.mWidth >= 768
    && frame->mConfig.mTextureSize.mHeight > 680;
  if (!hasGizmoStrip) {
    this->HideAllGizmoOverlays();
    return;
  }

  const uint32_t gizmoY = frame->mConfig.mTextureSize.mHeight - 680u;
  const PixelRect gizmoAmberSrc {{64u, gizmoY}, {32u, 32u}};
  const PixelRect gizmoGoldSrc {{96u, gizmoY}, {32u, 32u}};
  const PixelRect gizmoChevronSrc {{128u, gizmoY}, {128u, 32u}};
  const PixelRect gizmoDockSrc {{0u, gizmoY + 32u}, {768u, 72u}};
  const PixelRect gizmoKeyboardSrc {{0u, gizmoY + 104u}, {768u, 256u}};
  const PixelRect gizmoTabsMenuSrc {{0u, gizmoY + 360u}, {768u, 320u}};

  struct PendingGizmoQuad {
    GizmoOverlayState* mState {nullptr};
    Pose mPose {};
    float mWidthM {0.0f};
    float mTexelAspect {1.0f};
    uint32_t mSortOrder {1u};
    float mAlpha {1.0f};
  };
  std::vector<PendingGizmoQuad> pendingGizmos;
  bool needsGizmoFlush = false;

  const auto makeTint = [&](float opacity) -> DirectX::XMVECTORF32 {
    return DirectX::XMVECTORF32 {
      baseTint[0] * opacity,
      baseTint[1] * opacity,
      baseTint[2] * opacity,
      baseTint[3] * opacity,
    };
  };

  const auto renderGizmoTexture = [&](
                                    GizmoOverlayState& state,
                                    uint32_t texW,
                                    uint32_t texH,
                                    auto&& drawFn) {
    ctx->ClearRenderTargetView(
      mRenderTargetView.get(), DirectX::Colors::Transparent);
    mSpriteBatch->Begin(mRenderTargetView.get(), MaxViewRenderSize);
    drawFn();
    mSpriteBatch->End();
    const D3D11_BOX copyBox {0u, 0u, 0u, texW, texH, 1u};
    ctx->CopySubresourceRegion(
      state.mTexture.get(), 0, 0, 0, 0, mBufferTexture.get(), 0, &copyBox);
    needsGizmoFlush = true;
  };

  // 1. Per-overlay bottom chevron handle or expanded VR Control Bar
  const size_t dockCount =
    (std::min)(visuals.mDockBars.size(), static_cast<size_t>(MaxViewCount));
  for (size_t di = 0; di < dockCount; ++di) {
    const auto& dockBar = visuals.mDockBars[di];
    const bool isHoveredDock =
      (visuals.mHoveredDockLayerID == dockBar.mLayerID);
    if (!dockBar.mExpanded) {
      this->HideGizmoOverlay(mDockOverlays[di]);
      auto& chevron = mChevronOverlays[di];
      if (!this->EnsureGizmoOverlay(
            chevron,
            128u,
            32u,
            std::format("chevron.{}", di),
            "VDXROVR Dock Handle")) {
        return;
      }
      const float alpha = isHoveredDock ? 0.98f : 0.80f;
      renderGizmoTexture(chevron, 128u, 32u, [&]() {
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoChevronSrc,
          {{0u, 0u}, {128u, 32u}},
          makeTint(alpha));
      });
      const float safeH = (std::max)(dockBar.mSize.y, 1e-4f);
      pendingGizmos.push_back({
        .mState = &chevron,
        .mPose = dockBar.mPose,
        .mWidthM = dockBar.mSize.x,
        .mTexelAspect = (dockBar.mSize.x / safeH) * (32.0f / 128.0f),
        .mSortOrder = 1u,
        .mAlpha = 1.0f,
      });
    } else {
      this->HideGizmoOverlay(mChevronOverlays[di]);
      auto& dock = mDockOverlays[di];
      if (!this->EnsureGizmoOverlay(
            dock,
            768u,
            72u,
            std::format("dock.{}", di),
            "VDXROVR Control Bar")) {
        return;
      }
      renderGizmoTexture(dock, 768u, 72u, [&]() {
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoDockSrc,
          {{0u, 0u}, {768u, 72u}},
          makeTint(0.96f));
        if (visuals.mDockBars.size() > 1) {
          const auto barMode =
            GetEffectiveFollowMode(dockBar.mEffectiveHeadFollow);
          float au0 = 0.0f;
          float au1 = 0.0f;
          if (barMode == VRFollowMode::WorldLocked) {
            au0 = 0.008f;
            au1 = 0.104f;
          } else if (
            barMode == VRFollowMode::HeadFollowLazy
            || barMode == VRFollowMode::HeadFollowSmooth
            || barMode == VRFollowMode::HeadLocked) {
            au0 = 0.110f;
            au1 = 0.236f;
          } else if (barMode == VRFollowMode::LeftHand) {
            au0 = 0.242f;
            au1 = 0.344f;
          } else if (barMode == VRFollowMode::RightHand) {
            au0 = 0.350f;
            au1 = 0.452f;
          }
          if (au1 > au0) {
            const uint32_t ax = static_cast<uint32_t>(au0 * 768.0f);
            const uint32_t aw =
              (std::max)(4u, static_cast<uint32_t>((au1 - au0) * 768.0f));
            mSpriteBatch->Draw(
              frame->mShaderResourceView,
              gizmoAmberSrc,
              {{ax, 10u}, {aw, 52u}},
              makeTint(0.32f));
          }
        }
        if (
          visuals.mHasTabsMenu
          && visuals.mTabsMenuLayerID == dockBar.mLayerID) {
          const uint32_t tx = static_cast<uint32_t>(0.630f * 768.0f);
          const uint32_t tw =
            static_cast<uint32_t>((0.722f - 0.630f) * 768.0f);
          mSpriteBatch->Draw(
            frame->mShaderResourceView,
            gizmoAmberSrc,
            {{tx, 10u}, {tw, 52u}},
            makeTint(0.36f));
        }
        if (
          visuals.mHasKeyboard
          && visuals.mKeyboardLayerID == dockBar.mLayerID) {
          const uint32_t kx = static_cast<uint32_t>(0.728f * 768.0f);
          const uint32_t kw =
            static_cast<uint32_t>((0.794f - 0.728f) * 768.0f);
          mSpriteBatch->Draw(
            frame->mShaderResourceView,
            gizmoAmberSrc,
            {{kx, 10u}, {kw, 52u}},
            makeTint(0.36f));
        }
        if (
          isHoveredDock
          && visuals.mHoveredDockButton != VRDockButton::None) {
          float u0 = 0.0f;
          float u1 = 0.0f;
          switch (visuals.mHoveredDockButton) {
            case VRDockButton::World: u0 = 0.008f; u1 = 0.104f; break;
            case VRDockButton::Head: u0 = 0.110f; u1 = 0.236f; break;
            case VRDockButton::LeftHand: u0 = 0.242f; u1 = 0.344f; break;
            case VRDockButton::RightHand: u0 = 0.350f; u1 = 0.452f; break;
            case VRDockButton::DistMinus: u0 = 0.460f; u1 = 0.506f; break;
            case VRDockButton::DistPlus: u0 = 0.576f; u1 = 0.622f; break;
            case VRDockButton::Tabs: u0 = 0.630f; u1 = 0.722f; break;
            case VRDockButton::Keyboard: u0 = 0.728f; u1 = 0.794f; break;
            case VRDockButton::SpawnTab:
              u0 = 0.800f;
              u1 = visuals.mCanCloseOverlay ? 0.916f : 0.990f;
              break;
            case VRDockButton::CloseOverlay:
              if (visuals.mCanCloseOverlay) {
                u0 = 0.922f;
                u1 = 0.990f;
              }
              break;
            case VRDockButton::Toggle: u0 = 0.420f; u1 = 0.580f; break;
            default: break;
          }
          if (u1 > u0) {
            const uint32_t hx = static_cast<uint32_t>(u0 * 768.0f);
            const uint32_t hw =
              (std::max)(4u, static_cast<uint32_t>((u1 - u0) * 768.0f));
            mSpriteBatch->Draw(
              frame->mShaderResourceView,
              gizmoGoldSrc,
              {{hx, 8u}, {hw, 56u}},
              makeTint(0.24f));
          }
        }
      });
      const float safeH = (std::max)(dockBar.mSize.y, 1e-4f);
      pendingGizmos.push_back({
        .mState = &dock,
        .mPose = dockBar.mPose,
        .mWidthM = dockBar.mSize.x,
        .mTexelAspect = (dockBar.mSize.x / safeH) * (72.0f / 768.0f),
        .mSortOrder = 1u,
        .mAlpha = 1.0f,
      });
    }
  }
  for (size_t di = dockCount; di < MaxViewCount; ++di) {
    this->HideGizmoOverlay(mChevronOverlays[di]);
    this->HideGizmoOverlay(mDockOverlays[di]);
  }

  // 2. 3D VR Tabs Manager panel
  if (visuals.mHasTabsMenu) {
    if (!this->EnsureGizmoOverlay(
          mTabsMenuOverlay, 768u, 320u, "tabsmenu", "VDXROVR Tabs")) {
      return;
    }
    renderGizmoTexture(mTabsMenuOverlay, 768u, 320u, [&]() {
      mSpriteBatch->Draw(
        frame->mShaderResourceView,
        gizmoTabsMenuSrc,
        {{0u, 0u}, {768u, 320u}},
        makeTint(0.97f));
      if (
        visuals.mTabsMenuHovered
        && visuals.mTabsMenuHoveredU1 > visuals.mTabsMenuHoveredU0
        && visuals.mTabsMenuHoveredV1 > visuals.mTabsMenuHoveredV0) {
        const uint32_t hx = static_cast<uint32_t>(
          std::clamp(visuals.mTabsMenuHoveredU0, 0.0f, 1.0f) * 768.0f);
        const uint32_t hy = static_cast<uint32_t>(
          std::clamp(visuals.mTabsMenuHoveredV0, 0.0f, 1.0f) * 320.0f);
        const uint32_t hw = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mTabsMenuHoveredU1 - visuals.mTabsMenuHoveredU0) * 768.0f));
        const uint32_t hh = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mTabsMenuHoveredV1 - visuals.mTabsMenuHoveredV0) * 320.0f));
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoGoldSrc,
          {{hx, hy}, {hw, hh}},
          makeTint(0.24f));
      }
    });
    const float safeH = (std::max)(visuals.mTabsMenuSize.y, 1e-4f);
    pendingGizmos.push_back({
      .mState = &mTabsMenuOverlay,
      .mPose = visuals.mTabsMenuPose,
      .mWidthM = visuals.mTabsMenuSize.x,
      .mTexelAspect = (visuals.mTabsMenuSize.x / safeH) * (320.0f / 768.0f),
      .mSortOrder = 2u,
      .mAlpha = 1.0f,
    });
  } else {
    this->HideGizmoOverlay(mTabsMenuOverlay);
  }

  // 3. 3D VR Virtual Keyboard panel
  if (visuals.mHasKeyboard) {
    if (!this->EnsureGizmoOverlay(
          mKeyboardOverlay, 768u, 256u, "keyboard", "VDXROVR Keyboard")) {
      return;
    }
    renderGizmoTexture(mKeyboardOverlay, 768u, 256u, [&]() {
      mSpriteBatch->Draw(
        frame->mShaderResourceView,
        gizmoKeyboardSrc,
        {{0u, 0u}, {768u, 256u}},
        makeTint(0.96f));
      if (
        visuals.mKeyboardHovered
        && visuals.mKeyboardHoveredU1 > visuals.mKeyboardHoveredU0
        && visuals.mKeyboardHoveredV1 > visuals.mKeyboardHoveredV0) {
        const uint32_t hx = static_cast<uint32_t>(
          std::clamp(visuals.mKeyboardHoveredU0, 0.0f, 1.0f) * 768.0f);
        const uint32_t hy = static_cast<uint32_t>(
          std::clamp(visuals.mKeyboardHoveredV0, 0.0f, 1.0f) * 256.0f);
        const uint32_t hw = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mKeyboardHoveredU1 - visuals.mKeyboardHoveredU0) * 768.0f));
        const uint32_t hh = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mKeyboardHoveredV1 - visuals.mKeyboardHoveredV0) * 256.0f));
        mSpriteBatch->Draw(
          frame->mShaderResourceView,
          gizmoGoldSrc,
          {{hx, hy}, {hw, hh}},
          makeTint(0.28f));
      }
    });
    const float safeH = (std::max)(visuals.mKeyboardSize.y, 1e-4f);
    pendingGizmos.push_back({
      .mState = &mKeyboardOverlay,
      .mPose = visuals.mKeyboardPose,
      .mWidthM = visuals.mKeyboardSize.x,
      .mTexelAspect = (visuals.mKeyboardSize.x / safeH) * (256.0f / 768.0f),
      .mSortOrder = 3u,
      .mAlpha = 1.0f,
    });
  } else {
    this->HideGizmoOverlay(mKeyboardOverlay);
  }

  // 4. Laser pointer ray
  const Vector3 beamVec = visuals.mRayEndWorld - visuals.mRayStartWorld;
  const float beamLen = beamVec.Length();
  const bool showBeam = visuals.mHasRay && beamLen > 0.03f;
  if (showBeam) {
    if (!mBeamOverlay) {
      auto key = std::format("{}.laserbeam", ProjectReverseDomainA);
      OVERLAY_CHECK(
        CreateOverlay, key.c_str(), "VDXROVR Laser", &mBeamOverlay);
      vr::Texture_t vrt {
        .handle = mBeamSharedHandle,
        .eType = vr::TextureType_DXGISharedHandle,
        .eColorSpace = vr::ColorSpace_Auto,
      };
      OVERLAY_CHECK(SetOverlayTexture, mBeamOverlay, &vrt);
      OVERLAY_CHECK(
        SetOverlayFlag,
        mBeamOverlay,
        vr::VROverlayFlags_IsPremultiplied,
        SHM::SHARED_TEXTURE_IS_PREMULTIPLIED);
    }
    winrt::com_ptr<ID3D11Resource> srcRes;
    frame->mShaderResourceView->GetResource(srcRes.put());
    const D3D11_BOX beamBox {0u, gizmoY, 0u, 32u, gizmoY + 32u, 1u};
    ctx->CopySubresourceRegion(
      mBeamTexture.get(), 0, 0, 0, 0, srcRes.get(), 0, &beamBox);
    needsGizmoFlush = true;
  } else if (mBeamOverlay && mBeamVisible) {
    OVERLAY_CHECK(HideOverlay, mBeamOverlay);
    mBeamVisible = false;
  }

  // Single GPU flush for all gizmos + beam
  if (needsGizmoFlush) {
    const auto gizmoFence = ++mFenceValue;
    winrt::check_hresult(ctx->Signal(mFence.get(), gizmoFence));
    winrt::check_hresult(
      mFence->SetEventOnCompletion(gizmoFence, mGPUFlushEvent.get()));
    WaitForSingleObject(mGPUFlushEvent.get(), INFINITE);
  }

  for (const auto& g : pendingGizmos) {
    const Matrix transform = (
      Matrix::CreateFromQuaternion(g.mPose.mOrientation)
      * Matrix::CreateTranslation(g.mPose.mPosition)
    ).Transpose();
    OVERLAY_CHECK(SetOverlaySortOrder, g.mState->mOverlay, g.mSortOrder);
    OVERLAY_CHECK(SetOverlayAlpha, g.mState->mOverlay, g.mAlpha);
    OVERLAY_CHECK(SetOverlayWidthInMeters, g.mState->mOverlay, g.mWidthM);
    OVERLAY_CHECK(SetOverlayTexelAspect, g.mState->mOverlay, g.mTexelAspect);
    OVERLAY_CHECK(
      SetOverlayTransformAbsolute,
      g.mState->mOverlay,
      vr::TrackingUniverseStanding,
      reinterpret_cast<const vr::HmdMatrix34_t*>(&transform));
    if (!g.mState->mVisible) {
      OVERLAY_CHECK(ShowOverlay, g.mState->mOverlay);
      g.mState->mVisible = true;
    }
  }

  if (showBeam) {
    const Vector3 up = beamVec / beamLen;
    const Vector3 center =
      (visuals.mRayStartWorld + visuals.mRayEndWorld) * 0.5f;
    Vector3 toHmd = hmdPose.mPosition - center;
    if (toHmd.LengthSquared() < 1e-6f) {
      toHmd = Vector3::Backward;
    } else {
      toHmd.Normalize();
    }
    Vector3 right = up.Cross(toHmd);
    if (right.LengthSquared() < 1e-6f) {
      right = Vector3::UnitX;
    } else {
      right.Normalize();
    }
    Vector3 forward = right.Cross(up);
    forward.Normalize();
    Matrix rotMat(
      right.x, right.y, right.z, 0.0f,
      up.x, up.y, up.z, 0.0f,
      forward.x, forward.y, forward.z, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f);
    const Matrix transform =
      (rotMat * Matrix::CreateTranslation(center)).Transpose();
    OVERLAY_CHECK(SetOverlaySortOrder, mBeamOverlay, 4);
    OVERLAY_CHECK(SetOverlayAlpha, mBeamOverlay, 0.72f);
    OVERLAY_CHECK(SetOverlayWidthInMeters, mBeamOverlay, 0.006f);
    OVERLAY_CHECK(SetOverlayTexelAspect, mBeamOverlay, 0.006f / beamLen);
    OVERLAY_CHECK(
      SetOverlayTransformAbsolute,
      mBeamOverlay,
      vr::TrackingUniverseStanding,
      reinterpret_cast<const vr::HmdMatrix34_t*>(&transform));
    if (!mBeamVisible) {
      OVERLAY_CHECK(ShowOverlay, mBeamOverlay);
      mBeamVisible = true;
    }
  }
}

bool SteamVRKneeboard::EnsureGizmoOverlay(
  GizmoOverlayState& state,
  const uint32_t width,
  const uint32_t height,
  const std::string_view keySuffix,
  const char* friendlyName) {
  if (!state.mTexture) {
    auto d3d = mDXR.mD3D11Device.get();
    D3D11_TEXTURE2D_DESC desc {
      .Width = width,
      .Height = height,
      .MipLevels = 1,
      .ArraySize = 1,
      .Format = SHM::SHARED_TEXTURE_PIXEL_FORMAT,
      .SampleDesc = {1, 0},
      .BindFlags = D3D11_BIND_SHADER_RESOURCE,
      .MiscFlags = D3D11_RESOURCE_MISC_SHARED,
    };
    check_hresult(d3d->CreateTexture2D(&desc, nullptr, state.mTexture.put()));
    check_hresult(state.mTexture.as<IDXGIResource>()->GetSharedHandle(
      &state.mSharedHandle));
  }
  if (!state.mOverlay) {
    const auto key = std::format("{}.{}", ProjectReverseDomainA, keySuffix);
    if (!overlay_check(
          mIVROverlay->CreateOverlay(key.c_str(), friendlyName, &state.mOverlay),
          "CreateOverlay")) {
      this->Reset();
      return false;
    }
    vr::Texture_t vrt {
      .handle = state.mSharedHandle,
      .eType = vr::TextureType_DXGISharedHandle,
      .eColorSpace = vr::ColorSpace_Auto,
    };
    if (!overlay_check(
          mIVROverlay->SetOverlayTexture(state.mOverlay, &vrt),
          "SetOverlayTexture")) {
      this->Reset();
      return false;
    }
    if (!overlay_check(
          mIVROverlay->SetOverlayFlag(
            state.mOverlay,
            vr::VROverlayFlags_IsPremultiplied,
            SHM::SHARED_TEXTURE_IS_PREMULTIPLIED),
          "SetOverlayFlag")) {
      this->Reset();
      return false;
    }
  }
  return true;
}

void SteamVRKneeboard::HideGizmoOverlay(GizmoOverlayState& state) {
  if (state.mOverlay && state.mVisible && mIVROverlay) {
    state.mVisible = false;
    mIVROverlay->HideOverlay(state.mOverlay);
  }
}

void SteamVRKneeboard::HideAllGizmoOverlays() {
  if (mBeamOverlay && mBeamVisible && mIVROverlay) {
    mBeamVisible = false;
    mIVROverlay->HideOverlay(mBeamOverlay);
  }
  for (auto& gizmo: mChevronOverlays) {
    this->HideGizmoOverlay(gizmo);
  }
  for (auto& gizmo: mDockOverlays) {
    this->HideGizmoOverlay(gizmo);
  }
  this->HideGizmoOverlay(mTabsMenuOverlay);
  this->HideGizmoOverlay(mKeyboardOverlay);
}

void SteamVRKneeboard::HideAllOverlays() {
  this->HideAllGizmoOverlays();
  for (auto& layerState: mLayers) {
    if (layerState.mOverlay && layerState.mVisible) {
      layerState.mVisible = false;
      mIVROverlay->HideOverlay(layerState.mOverlay);
    }
  }
}

std::optional<SteamVRKneeboard::Pose> SteamVRKneeboard::GetHandMountPose(
  const VRFollowMode mode,
  const float displayTime) {
  if (
    mode != VRFollowMode::LeftHand && mode != VRFollowMode::RightHand) {
    return std::nullopt;
  }
  if (!mIVRSystem) {
    return std::nullopt;
  }
  const auto role = (mode == VRFollowMode::LeftHand)
    ? vr::TrackedControllerRole_LeftHand
    : vr::TrackedControllerRole_RightHand;
  const auto deviceIndex =
    mIVRSystem->GetTrackedDeviceIndexForControllerRole(role);
  if (
    deviceIndex == vr::k_unTrackedDeviceIndexInvalid
    || deviceIndex >= vr::k_unMaxTrackedDeviceCount) {
    return std::nullopt;
  }
  std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> poses {};
  mIVRSystem->GetDeviceToAbsoluteTrackingPose(
    vr::TrackingUniverseStanding,
    displayTime,
    poses.data(),
    static_cast<uint32_t>(poses.size()));
  const auto& pose = poses[deviceIndex];
  if (!(pose.bDeviceIsConnected && pose.bPoseIsValid)) {
    return std::nullopt;
  }
  const auto& f = pose.mDeviceToAbsoluteTracking.m;
  // clang-format off
  Matrix m {
    f[0][0], f[1][0], f[2][0], 0,
    f[0][1], f[1][1], f[2][1], 0,
    f[0][2], f[1][2], f[2][2], 0,
    f[0][3], f[1][3], f[2][3], 1
  };
  // clang-format on
  return Pose {
    .mPosition = m.Translation(),
    .mOrientation = Quaternion::CreateFromRotationMatrix(m),
  };
}

std::array<SteamVRKneeboard::ControllerInput, 2>
SteamVRKneeboard::PollControllerInputs(
  const uint8_t preferredHand,
  const float displayTime) {
  std::array<ControllerInput, 2> out {};
  if (!mIVRSystem) {
    return out;
  }

  std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> poses {};
  mIVRSystem->GetDeviceToAbsoluteTrackingPose(
    vr::TrackingUniverseStanding,
    displayTime,
    poses.data(),
    static_cast<uint32_t>(poses.size()));

  const std::array<uint8_t, 2> order {
    static_cast<uint8_t>(preferredHand % 2),
    static_cast<uint8_t>(1 - (preferredHand % 2)),
  };

  std::array<vr::TrackedDeviceIndex_t, 2> handDevices {
    mIVRSystem->GetTrackedDeviceIndexForControllerRole(
      vr::TrackedControllerRole_LeftHand),
    mIVRSystem->GetTrackedDeviceIndexForControllerRole(
      vr::TrackedControllerRole_RightHand),
  };
  for (vr::TrackedDeviceIndex_t idx = vr::k_unTrackedDeviceIndex_Hmd + 1;
       idx < vr::k_unMaxTrackedDeviceCount;
       ++idx) {
    if (handDevices[0] < vr::k_unMaxTrackedDeviceCount
        && handDevices[1] < vr::k_unMaxTrackedDeviceCount) {
      break;
    }
    if (
      idx == handDevices[0] || idx == handDevices[1]
      || !poses[idx].bDeviceIsConnected || !poses[idx].bPoseIsValid
      || mIVRSystem->GetTrackedDeviceClass(idx)
        != vr::TrackedDeviceClass_Controller) {
      continue;
    }
    if (handDevices[1] >= vr::k_unMaxTrackedDeviceCount) {
      handDevices[1] = idx;
    } else if (handDevices[0] >= vr::k_unMaxTrackedDeviceCount) {
      handDevices[0] = idx;
    }
  }

  for (size_t slotIdx = 0; slotIdx < 2; ++slotIdx) {
    const uint8_t hand = order[slotIdx];
    const auto deviceIndex = handDevices[hand];
    if (
      deviceIndex == vr::k_unTrackedDeviceIndexInvalid
      || deviceIndex >= vr::k_unMaxTrackedDeviceCount) {
      continue;
    }
    const auto& pose = poses[deviceIndex];
    if (!(pose.bDeviceIsConnected && pose.bPoseIsValid)) {
      continue;
    }
    vr::VRControllerState_t cs {};
    if (!mIVRSystem->GetControllerState(deviceIndex, &cs, sizeof(cs))) {
      continue;
    }
    const auto& f = pose.mDeviceToAbsoluteTracking.m;
    // clang-format off
    Matrix m {
      f[0][0], f[1][0], f[2][0], 0,
      f[0][1], f[1][1], f[2][1], 0,
      f[0][2], f[1][2], f[2][2], 0,
      f[0][3], f[1][3], f[2][3], 1
    };
    // clang-format on
    const bool gripHeld =
      (cs.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_Grip)) != 0
      || cs.rAxis[2].x > 0.55f;
    const bool triggerHeld =
      (cs.ulButtonPressed
       & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Trigger))
        != 0
      || cs.rAxis[1].x > 0.55f;
    const bool secondaryHeld =
      (cs.ulButtonPressed
       & vr::ButtonMaskFromId(vr::k_EButton_ApplicationMenu))
      != 0;
    const bool middleHeld =
      (cs.ulButtonPressed
       & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Touchpad))
      != 0;
    const float stickX = cs.rAxis[0].x;
    const float stickY = cs.rAxis[0].y;

    out[slotIdx] = {
      .mValid = true,
      .mHandIndex = hand,
      .mAimPose =
        {
          .mPosition = m.Translation(),
          .mOrientation = Quaternion::CreateFromRotationMatrix(m),
        },
      .mGripHeld = gripHeld,
      .mTriggerHeld = triggerHeld,
      .mSecondaryHeld = secondaryHeld,
      .mMiddleHeld = middleHeld,
      .mThumbstickY = stickY,
      .mThumbstickX = stickX,
    };
  }
  return out;
}

std::optional<SteamVRKneeboard::Pose> SteamVRKneeboard::GetHMDPose(
  float displayTime) {
  static uint64_t sCacheKey = ~(0ui64);
  static Pose sCache {};

  if (this->mFrameCounter == sCacheKey) {
    return sCache;
  }

  vr::TrackedDevicePose_t hmdPose {
    .bPoseIsValid = false,
    .bDeviceIsConnected = false,
  };
  mIVRSystem->GetDeviceToAbsoluteTrackingPose(
    vr::TrackingUniverseStanding, displayTime, &hmdPose, 1);
  if (!(hmdPose.bDeviceIsConnected && hmdPose.bPoseIsValid)) {
    return {};
  }

  const auto& f = hmdPose.mDeviceToAbsoluteTracking.m;
  // clang-format off
  Matrix m {
    f[0][0], f[1][0], f[2][0], 0,
    f[0][1], f[1][1], f[2][1], 0,
    f[0][2], f[1][2], f[2][2], 0,
    f[0][3], f[1][3], f[2][3], 1
  };
  // clang-format on
  sCache = {
    .mPosition = m.Translation(),
    .mOrientation = Quaternion::CreateFromRotationMatrix(m),
  };
  sCacheKey = mFrameCounter;
  return sCache;
}// namespace VDXROVR

static bool IsSteamVRRunning() {
  static bool sIsRunning = false;
  VDXROVR_TraceLoggingScope("IsSteamVRRunning()");
  // We 'should' just call `vr::VR_Init()` and check the result, but it leaks:
  // https://github.com/ValveSoftware/openvr/issues/310
  //
  // Reproduced with OpenVR v1.16.8 and SteamVR v1.20.4 (latest as of
  // 2022-01-13)
  //
  // Also reproduced with vr::VR_IsHmdPresent()
  const auto processes = EnumerateProcesses();
  if (!processes) [[unlikely]] {
    fatal(
      "EnumerateProceses() failed with {:#x}",
      static_cast<uint32_t>(processes.error()));
  }

  static constexpr std::wstring_view SteamVRExecutable {L"vrmonitor.exe"};

  sIsRunning = false;

  for (auto&& process: processes) {
    if (std::wstring_view(process.pProcessName) == SteamVRExecutable) {
      sIsRunning = true;
      break;
    }
  }

  return sIsRunning;
}

task<void> SteamVRKneeboard::Run(std::stop_token stopToken) {
  if (!vr::VR_IsRuntimeInstalled()) {
    dprint("Stopping OpenVR support, no runtime installed.");
    co_return;
  }

  const auto inactiveSleep = std::chrono::seconds(1);
  const auto frameSleep =
    std::chrono::microseconds((1000 * 1000) / FramesPerSecond);

  dprint("Initializing OpenVR support");

  mGPUFlushEvent.close();
  mGPUFlushEvent = winrt::handle {CreateEventW(nullptr, false, false, nullptr)};

  while (!stopToken.stop_requested()) {
    if (
      IsSteamVRRunning() && vr::VR_IsHmdPresent() && this->InitializeOpenVR()) {
      this->Tick();
      if (this->mIVROverlay) {
        this->mIVROverlay->WaitFrameSync(
          felly::numeric_cast<uint32_t>(frameSleep.count()));
      } else {
        if (!co_await resume_after(frameSleep, stopToken)) {
          co_return;
        }
      }
      continue;
    }

    if (!co_await resume_after(inactiveSleep, stopToken)) {
      co_return;
    }
  }
  dprint("Shutting down OpenVR support - stop requested");

  // Free resources in the same thread we allocated them
  this->Reset();
  dprint("Exiting OpenVR thread");
}

void SteamVRKneeboard::InitializeLayer(size_t layerIndex) {
  if (mLayers.at(layerIndex).mOverlay) {
    return;
  }

  auto& layerState = mLayers.at(layerIndex);
  auto key = std::format("{}.{}", ProjectReverseDomainA, layerIndex);
  auto name = std::format("VDXROVR {}", layerIndex + 1);

  OVERLAY_CHECK(CreateOverlay, key.c_str(), name.c_str(), &layerState.mOverlay);

  dprint("Created OpenVR overlay {}", layerIndex);

  vr::Texture_t vrt {
    .handle = layerState.mSharedHandle,
    .eType = vr::TextureType_DXGISharedHandle,
    .eColorSpace = vr::ColorSpace_Auto,
  };

  OVERLAY_CHECK(SetOverlayTexture, layerState.mOverlay, &vrt);
  OVERLAY_CHECK(
    SetOverlayFlag,
    layerState.mOverlay,
    vr::VROverlayFlags_IsPremultiplied,
    SHM::SHARED_TEXTURE_IS_PREMULTIPLIED);
}

}// namespace VDXROVR
