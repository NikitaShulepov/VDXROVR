// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once
#define XR_USE_GRAPHICS_API_VULKAN

#include "OpenXRKneeboard.hpp"

#include <VDXROVR/SHM/Vulkan.hpp>
#include <VDXROVR/Vulkan.hpp>
#include <VDXROVR/Vulkan/ExtendedCreateInfo.hpp>
#include <VDXROVR/Vulkan/SpriteBatch.hpp>

#include <VDXROVR/config.hpp>

#include <shims/vulkan/vulkan.h>

#include <openxr/openxr_platform.h>

#include <d3d11_4.h>

#include <array>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace VDXROVR {

class OpenXRVulkanKneeboard final : public OpenXRKneeboard {
 public:
  using VkInstanceCreateInfo = Vulkan::CombinedCreateInfo<
    Vulkan::SpriteBatch::InstanceCreateInfo,
    SHM::Vulkan::InstanceCreateInfo>;
  using VkDeviceCreateInfo = Vulkan::CombinedCreateInfo<
    Vulkan::SpriteBatch::DeviceCreateInfo,
    SHM::Vulkan::DeviceCreateInfo>;

  OpenXRVulkanKneeboard() = delete;
  OpenXRVulkanKneeboard(
    XrInstance,
    XrSystemId,
    XrSession,
    OpenXRRuntimeID,
    const std::shared_ptr<OpenXRNext>&,
    const XrGraphicsBindingVulkanKHR&,
    const VkAllocationCallbacks*,
    PFN_vkGetInstanceProcAddr pfnVkGetInstanceProcAddr);
  ~OpenXRVulkanKneeboard();

  void OnAppSwapchainCreated(
    XrSwapchain swapchain,
    const XrSwapchainCreateInfo& createInfo) override;
  void OnAppSwapchainDestroyed(XrSwapchain swapchain) override;
  void OnAppSwapchainImageAcquired(
    XrSwapchain swapchain,
    uint32_t imageIndex) override;
  void OnAppSwapchainImageReleased(XrSwapchain swapchain) override;

 protected:
  VRMirrorGraphicsApi GetMirrorGraphicsApi() const noexcept override {
    return VRMirrorGraphicsApi::Vulkan;
  }
  bool CaptureMirrorFrame(
    const OpenXRMirror::CaptureRequest& request,
    std::vector<uint8_t>& outBgra,
    uint32_t& outWidth,
    uint32_t& outHeight,
    uint32_t& outSourceWidth,
    uint32_t& outSourceHeight) override;
  void OnMirrorConsumerInactive() override;
  void OnEndFrameComplete() noexcept override;
  SHM::Reader& GetSHM() override;
  XrSwapchain CreateSwapchain(XrSession, const PixelSize&) override;
  void ReleaseSwapchainResources(XrSwapchain) override;
  void RenderLayers(
    XrSwapchain swapchain,
    uint32_t swapchainTextureIndex,
    SHM::Frame,
    const std::span<SHM::LayerSprite>& layers) override;

 private:
  std::unique_ptr<VDXROVR::Vulkan::Dispatch> mVK;

  const VkAllocationCallbacks* mAllocator {nullptr};
  VkInstance mVKInstance {VK_NULL_HANDLE};
  VkPhysicalDevice mPhysicalDevice {VK_NULL_HANDLE};
  VkDevice mDevice {VK_NULL_HANDLE};
  VkQueue mQueue {VK_NULL_HANDLE};
  uint32_t mQueueFamilyIndex {~(0ui32)};
  uint32_t mQueueIndex {~(0ui32)};

  std::unique_ptr<Vulkan::SpriteBatch> mSpriteBatch;

  template <class T>
  using unique_vk = Vulkan::unique_vk<T>;

  unique_vk<VkCommandPool> mCommandPool;
  std::vector<VkCommandBuffer> mCommandBuffers;

  struct SwapchainBufferResources {
    VkImage mImage {VK_NULL_HANDLE};
    unique_vk<VkImageView> mImageView;
    unique_vk<VkFence> mCompletionFence;
    VkCommandBuffer mCommandBuffer {VK_NULL_HANDLE};
  };

  struct SwapchainResources {
    XrSwapchain mSwapchain {XR_NULL_HANDLE};
    std::vector<SwapchainBufferResources> mBufferResources;
    PixelSize mDimensions;
  };

  std::unordered_map<uint64_t, SwapchainResources> mSwapchainResources;

  std::unique_ptr<SHM::Vulkan::Reader> mSHM;

  struct TrackedAppSwapchain {
    XrSwapchain mSwapchain {XR_NULL_HANDLE};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mArraySize {1};
    uint32_t mSampleCount {1};
    VkFormat mFormat {VK_FORMAT_UNDEFINED};
    VkImageLayout mExpectedLayout {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    bool mEnumerated {false};
    std::vector<VkImage> mImages;
    std::deque<uint32_t> mAcquiredQueue;
    uint32_t mLastReleasedIndex {0};
    bool mHasReleased {false};
    uint64_t mLastReleaseEpoch {0};
    uint64_t mReleaseGeneration {0};
  };

  struct CachedCpuQuadTexture {
    uint64_t mSwapchainKey {0};
    uint64_t mGeneration {0};
    uint64_t mLastUsedMs {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mRowPitch {0};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    OpenXRMirror::OpaqueContentBounds mOpaqueBounds {};
    std::vector<uint8_t> mData;
  };

  struct CachedCpuOvlProj {
    uint64_t mSwapchainKey {0};
    uint64_t mGeneration {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    int32_t mValidX0 {0};
    int32_t mValidY0 {0};
    int32_t mValidX1 {0};
    int32_t mValidY1 {0};
    std::vector<uint8_t> mData;
    bool mValid {false};
  };

  struct QuadReadbackEntry {
    unique_vk<VkBuffer> mBuffer;
    unique_vk<VkDeviceMemory> mMemory;
    uint64_t mBufferBytes {0};
    uint64_t mCacheKey {0};
    uint64_t mSwapchainKey {0};
    uint64_t mReleaseGeneration {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mRowPitch {0};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    bool mValid {false};
  };

  struct MirrorVulkanSlot {
    VkCommandBuffer mCmdBuffer {VK_NULL_HANDLE};
    unique_vk<VkFence> mFence;
    unique_vk<VkImage> mBlitImage;
    unique_vk<VkDeviceMemory> mBlitMemory;
    unique_vk<VkBuffer> mReadbackBuffer;
    unique_vk<VkDeviceMemory> mReadbackMemory;
    unique_vk<VkImage> mBlitImageRight;
    unique_vk<VkDeviceMemory> mBlitMemoryRight;
    unique_vk<VkBuffer> mReadbackBufferRight;
    unique_vk<VkDeviceMemory> mReadbackMemoryRight;
    unique_vk<VkImage> mOvlProjBlitImage;
    unique_vk<VkDeviceMemory> mOvlProjBlitMemory;
    unique_vk<VkBuffer> mOvlProjReadbackBuffer;
    unique_vk<VkDeviceMemory> mOvlProjReadbackMemory;
    bool mOvlProjValid {false};
    bool mOvlProjUseCached {false};
    uint64_t mOvlProjSwapchainKey {0};
    uint64_t mOvlProjGeneration {0};
    int32_t mOvlProjValidX0 {0};
    int32_t mOvlProjValidY0 {0};
    int32_t mOvlProjValidX1 {0};
    int32_t mOvlProjValidY1 {0};
    OpenXRMirror::LayerBlendMode mOvlProjBlendMode {
      OpenXRMirror::LayerBlendMode::Premultiplied};
    bool mHasProjection {true};
    bool mRequestHadProjection {true};
    std::array<QuadReadbackEntry, OpenXRMirror::kMaxQuadTextures> mQuadTextures {};
    uint32_t mQuadTextureCount {0};
    std::array<OpenXRMirror::OverlayQuad, OpenXRMirror::kMaxOverlayQuads> mOverlayQuads {};
    uint32_t mOverlayQuadCount {0};
    VRMirrorEyeMode mEyeMode {VRMirrorEyeMode::BothRightDominant};
    XrPosef mLeftPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrPosef mRightPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrFovf mLeftFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrFovf mRightFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrRect2Di mLeftRect {};
    XrRect2Di mRightRect {};
    uint32_t mLeftTexW {0};
    uint32_t mLeftTexH {0};
    uint32_t mRightTexW {0};
    uint32_t mRightTexH {0};
    bool mHasRightEye {false};
    OpenXRMirror::BlendLayout mBlendLayout {};
    bool mBlendedFrame {false};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    bool mPending {false};
  };

  std::mutex mAppSwapchainsMutex;
  std::unordered_map<uint64_t, TrackedAppSwapchain> mAppSwapchains;
  unique_vk<VkCommandPool> mMirrorCommandPool;
  std::array<MirrorVulkanSlot, 3> mMirrorSlots;
  uint32_t mMirrorSlotHead {0};
  uint64_t mLastMirrorSubmitMs {0};
  uint64_t mMirrorBusyUntilMs {0};
  uint64_t mEndFrameEpoch {1};
  std::vector<uint8_t> mLastProjBgra;
  uint32_t mLastProjWidth {0};
  uint32_t mLastProjHeight {0};
  uint64_t mLastProjTimestampMs {0};
  std::vector<uint64_t> mDestroyedSwapchainKeys;
  std::unordered_map<uint64_t, CachedCpuQuadTexture> mQuadCpuCache;
  CachedCpuOvlProj mOvlProjCpuCache;

  void EnsureSwapchainImagesEnumerated(XrSwapchain swapchain) noexcept;
  uint32_t FindMemoryType(
    uint32_t typeBits,
    VkMemoryPropertyFlags requiredFlags) const noexcept;
  bool EnsureMirrorSlot(
    MirrorVulkanSlot& slot,
    uint32_t width,
    uint32_t height) noexcept;
  bool EnsureMirrorSlotRight(
    MirrorVulkanSlot& slot,
    uint32_t width,
    uint32_t height) noexcept;
  bool EnsureMirrorSlotOvlProj(
    MirrorVulkanSlot& slot,
    uint32_t width,
    uint32_t height) noexcept;
  bool EnsureMirrorSlotQuadBuffer(
    QuadReadbackEntry& entry,
    uint64_t requiredBytes) noexcept;

  void WaitForAllFences();
};

}// namespace VDXROVR
