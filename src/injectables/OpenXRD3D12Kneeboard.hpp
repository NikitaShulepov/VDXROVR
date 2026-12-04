// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once

#include "OpenXRKneeboard.hpp"

#include <VDXROVR/D3D12.hpp>
#include <VDXROVR/D3D12/Renderer.hpp>
#include <VDXROVR/SHM/D3D12.hpp>

#include <VDXROVR/config.hpp>

#include <d3d12.h>

#include <directxtk12/DescriptorHeap.h>
#include <directxtk12/GraphicsMemory.h>

#include <array>
#include <deque>
#include <mutex>
#include <vector>

struct XrGraphicsBindingD3D12KHR;

namespace VDXROVR {

class OpenXRD3D12Kneeboard final : public OpenXRKneeboard {
 public:
  OpenXRD3D12Kneeboard() = delete;
  OpenXRD3D12Kneeboard(
    XrInstance,
    XrSystemId,
    XrSession,
    OpenXRRuntimeID,
    const std::shared_ptr<OpenXRNext>&,
    const XrGraphicsBindingD3D12KHR&);
  ~OpenXRD3D12Kneeboard();

  void OnAppSwapchainCreated(
    XrSwapchain swapchain,
    const XrSwapchainCreateInfo& createInfo) override;
  void OnAppSwapchainDestroyed(XrSwapchain swapchain) override;
  void OnAppSwapchainImageAcquired(
    XrSwapchain swapchain,
    uint32_t imageIndex) override;
  void OnAppSwapchainImageReleased(XrSwapchain swapchain) override;
  void OnEndFrameComplete() noexcept override;

 protected:
  VRMirrorGraphicsApi GetMirrorGraphicsApi() const noexcept override {
    return VRMirrorGraphicsApi::D3D12;
  }
  bool CaptureMirrorFrame(
    const OpenXRMirror::CaptureRequest& request,
    std::vector<uint8_t>& outBgra,
    uint32_t& outWidth,
    uint32_t& outHeight,
    uint32_t& outSourceWidth,
    uint32_t& outSourceHeight) override;
  void OnMirrorConsumerInactive() override;
  SHM::Reader& GetSHM() override;
  XrSwapchain CreateSwapchain(XrSession, const PixelSize&) override;
  void ReleaseSwapchainResources(XrSwapchain) override;
  void RenderLayers(
    XrSwapchain swapchain,
    uint32_t swapchainTextureIndex,
    SHM::Frame,
    const std::span<SHM::LayerSprite>& layers) override;

 private:
  std::unique_ptr<SHM::D3D12::Reader> mSHM;

  std::unique_ptr<DirectX::GraphicsMemory> mGraphicsMemory;

  winrt::com_ptr<ID3D12Device> mDevice;
  winrt::com_ptr<ID3D12CommandQueue> mCommandQueue;

  using SwapchainBufferResources = D3D12::SwapchainBufferResources;
  using SwapchainResources = D3D12::SwapchainResources;

  std::unordered_map<XrSwapchain, SwapchainResources> mSwapchainResources;
  std::unique_ptr<D3D12::Renderer> mRenderer;

  struct TrackedAppSwapchain {
    XrSwapchain mSwapchain {XR_NULL_HANDLE};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mArraySize {1};
    DXGI_FORMAT mFormat {DXGI_FORMAT_UNKNOWN};
    D3D12_RESOURCE_STATES mExpectedState {D3D12_RESOURCE_STATE_RENDER_TARGET};
    bool mEnumerated {false};
    std::vector<winrt::com_ptr<ID3D12Resource>> mImages;
    std::deque<uint32_t> mAcquiredQueue;
    uint32_t mLastReleasedIndex {0};
    bool mHasReleased {false};
    uint64_t mLastReleaseEpoch {0};
    uint64_t mReleaseGeneration {0};
  };

  struct CachedQuadImage {
    uint64_t mSwapchainKey {0};
    uint32_t mArrayLayer {0};
    uint64_t mReleaseGeneration {0};
    uint64_t mLastUsedTick {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mRowPitch {0};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    OpenXRMirror::OpaqueContentBounds mOpaqueBounds {};
    std::vector<uint8_t> mBytes;
  };

  struct QuadReadbackEntry {
    winrt::com_ptr<ID3D12Resource> mBuffer;
    uint64_t mBufferBytes {0};
    uint64_t mCacheKey {0};
    uint64_t mSwapchainKey {0};
    uint32_t mArrayLayer {0};
    uint64_t mReleaseGeneration {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mRowPitch {0};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    bool mValid {false};
  };

  struct MirrorReadbackSlot {
    winrt::com_ptr<ID3D12CommandAllocator> mAllocator;
    winrt::com_ptr<ID3D12Resource> mReadbackBuffer;
    winrt::com_ptr<ID3D12Resource> mRightReadbackBuffer;
    uint64_t mBufferBytes {0};
    uint64_t mRightBufferBytes {0};
    uint64_t mFenceValue {0};
    bool mHasProjection {true};
    bool mRequestHadProjection {false};
    uint64_t mOverlaySwapchainKey {0};
    uint32_t mSrcWidth {0};
    uint32_t mSrcHeight {0};
    uint32_t mRowPitch {0};
    DXGI_FORMAT mFormat {DXGI_FORMAT_UNKNOWN};
    XrRect2Di mCropRect {};
    uint32_t mRightSrcWidth {0};
    uint32_t mRightSrcHeight {0};
    uint32_t mRightRowPitch {0};
    DXGI_FORMAT mRightFormat {DXGI_FORMAT_UNKNOWN};
    XrRect2Di mRightCropRect {};
    bool mRightSameBuffer {false};
    bool mHasRightEye {false};
    std::array<QuadReadbackEntry, OpenXRMirror::kMaxQuadTextures> mQuadTextures {};
    uint32_t mQuadTextureCount {0};
    std::array<OpenXRMirror::OverlayQuad, OpenXRMirror::kMaxOverlayQuads> mOverlayQuads {};
    uint32_t mOverlayQuadCount {0};
    XrFovf mLeftFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrFovf mRightFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrPosef mLeftPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrPosef mRightPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrQuaternionf mLeftOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    XrQuaternionf mRightOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    VRMirrorEyeMode mEyeMode {VRMirrorEyeMode::BothRightDominant};
    uint32_t mTargetWidth {0};
    uint32_t mTargetHeight {0};
    bool mPending {false};
  };

  std::mutex mAppSwapchainsMutex;
  std::unordered_map<uint64_t, TrackedAppSwapchain> mAppSwapchains;
  std::unordered_map<uint64_t, std::vector<winrt::com_ptr<ID3D12Resource>>>
    mOverlaySwapchainImages;
  winrt::com_ptr<ID3D12GraphicsCommandList> mMirrorCmdList;
  winrt::com_ptr<ID3D12Fence> mMirrorFence;
  HANDLE mMirrorFenceEvent {nullptr};
  uint64_t mMirrorFenceCounter {0};
  std::array<MirrorReadbackSlot, 3> mMirrorSlots;
  uint32_t mMirrorSlotHead {0};
  uint64_t mLastMirrorSubmitMs {0};
  uint64_t mMirrorBusyUntilMs {0};
  uint64_t mEndFrameEpoch {1};
  uint64_t mQuadCacheTick {0};
  std::vector<uint64_t> mDestroyedSwapchainKeys;
  std::unordered_map<uint64_t, CachedQuadImage> mQuadCpuCache;
  std::vector<uint8_t> mLastProjBgra;
  uint32_t mLastProjWidth {0};
  uint32_t mLastProjHeight {0};
  uint64_t mLastProjTimestampMs {0};

  void WaitForMirrorFence() noexcept;
  void EnsureSwapchainImagesEnumerated(XrSwapchain swapchain) noexcept;
  bool EnsureMirrorReadbackSlot(
    MirrorReadbackSlot& slot,
    uint64_t requiredBytes) noexcept;
};

}// namespace VDXROVR
