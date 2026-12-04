// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once

#include <VDXROVR/D3D11.hpp>
#include <VDXROVR/DXResources.hpp>
#include <VDXROVR/SHM.hpp>
#include <VDXROVR/SHM/D3D11.hpp>
#include <VDXROVR/VRKneeboard.hpp>
#include <VDXROVR/config.hpp>
#include <VDXROVR/task.hpp>

#include <shims/winrt/base.h>

#include <directxtk/SimpleMath.h>

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

#include <d3d11_1.h>
#include <openvr.h>

namespace VDXROVR {

class SteamVRKneeboard final : private VRKneeboard {
 public:
  SteamVRKneeboard();
  ~SteamVRKneeboard();

  task<void> Run(std::stop_token);

 protected:
  std::optional<Pose> GetHMDPose(float);

 private:
  using Matrix = DirectX::SimpleMath::Matrix;
  float GetDisplayTime();

  bool InitializeOpenVR();
  void Tick();
  void Reset();

  void HideAllOverlays();

  // Superclass of DXResources, but naming it like this for
  // consistency/familiarity in the code
  D3D11Resources mDXR;
  SHM::D3D11::Reader mSHM;
  uint64_t mFrameCounter = 0;
  std::optional<std::chrono::steady_clock::time_point> mLastFrameTime;
  std::optional<Pose> GetHandMountPose(VRFollowMode mode, float displayTime);
  std::array<ControllerInput, 2> PollControllerInputs(
    uint8_t preferredHand,
    float displayTime);

  vr::IVRSystem* mIVRSystem = nullptr;
  vr::IVROverlay* mIVROverlay = nullptr;

  std::unique_ptr<D3D11::SpriteBatch> mSpriteBatch;
  // Paint to buffer texture with variable opacity,
  // then atomically copy to OpenVR texture
  winrt::com_ptr<ID3D11Texture2D> mBufferTexture;
  winrt::com_ptr<ID3D11RenderTargetView> mRenderTargetView;
  winrt::com_ptr<ID3D11Fence> mFence;
  uint64_t mFenceValue {};
  winrt::handle mGPUFlushEvent;

  winrt::com_ptr<ID3D11Texture2D> mBeamTexture;
  HANDLE mBeamSharedHandle {};
  vr::VROverlayHandle_t mBeamOverlay {};
  bool mBeamVisible {false};

  struct GizmoOverlayState {
    winrt::com_ptr<ID3D11Texture2D> mTexture;
    // *NOT* an NT handle. Do not use CloseHandle() or winrt::handle
    HANDLE mSharedHandle {};
    vr::VROverlayHandle_t mOverlay {};
    bool mVisible {false};
  };
  std::array<GizmoOverlayState, MaxViewCount> mChevronOverlays;
  std::array<GizmoOverlayState, MaxViewCount> mDockOverlays;
  GizmoOverlayState mTabsMenuOverlay;
  GizmoOverlayState mKeyboardOverlay;

  bool EnsureGizmoOverlay(
    GizmoOverlayState& state,
    uint32_t width,
    uint32_t height,
    std::string_view keySuffix,
    const char* friendlyName);
  void HideGizmoOverlay(GizmoOverlayState& state);
  void HideAllGizmoOverlays();

  struct LayerState {
    bool mVisible = false;
    winrt::com_ptr<ID3D11Texture2D> mOpenVRTexture;
    vr::VROverlayHandle_t mOverlay {};
    uint64_t mFenceValue {};
    // *NOT* an NT handle. Do not use CloseHandle() or winrt::Handle
    HANDLE mSharedHandle {};
  };
  std::array<LayerState, MaxViewCount> mLayers;

  void InitializeLayer(size_t index);
};

}// namespace VDXROVR
