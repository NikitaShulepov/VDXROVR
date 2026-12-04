// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.

#include "OpenXRVulkanKneeboard.hpp"

#include "OpenXRNext.hpp"

#include <VDXROVR/dprint.hpp>
#include <VDXROVR/scope_exit.hpp>
#include <VDXROVR/tracing.hpp>

#include <shims/vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <d3d11_4.h>
#include <dxgi1_6.h>

template <class CharT>
struct std::formatter<VkResult, CharT> : std::formatter<int, CharT> {};

using VDXROVR::Vulkan::check_vkresult;

namespace VDXROVR {

OpenXRVulkanKneeboard::OpenXRVulkanKneeboard(
  XrInstance instance,
  XrSystemId systemID,
  XrSession session,
  OpenXRRuntimeID runtimeID,
  const std::shared_ptr<OpenXRNext>& next,
  const XrGraphicsBindingVulkanKHR& binding,
  const VkAllocationCallbacks* vulkanAllocator,
  PFN_vkGetInstanceProcAddr pfnVkGetInstanceProcAddr)
  : OpenXRKneeboard(instance, systemID, session, runtimeID, next) {
  dprint("{}", __FUNCTION__);
  TraceLoggingWrite(gTraceProvider, "OpenXRVulkanKneeboard()");

  mAllocator = vulkanAllocator;

  mVK = std::make_unique<Vulkan::Dispatch>(
    binding.instance, pfnVkGetInstanceProcAddr);
  mVKInstance = binding.instance;
  mPhysicalDevice = binding.physicalDevice;
  mDevice = binding.device;
  mQueueFamilyIndex = binding.queueFamilyIndex;
  mQueueIndex = binding.queueIndex;
  mVK->GetDeviceQueue(mDevice, mQueueFamilyIndex, mQueueIndex, &mQueue);

  mSpriteBatch = std::make_unique<Vulkan::SpriteBatch>(
    mVK.get(),
    mPhysicalDevice,
    mDevice,
    mAllocator,
    mQueueFamilyIndex,
    mQueueIndex);

  VkCommandPoolCreateInfo poolCreateInfo {
    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
    .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
      | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    .queueFamilyIndex = mQueueFamilyIndex,
  };
  mCommandPool =
    mVK->make_unique<VkCommandPool>(mDevice, &poolCreateInfo, nullptr);

  mSHM = std::make_unique<SHM::Vulkan::Reader>(
    SHM::ConsumerKind::OpenXR_Vulkan2,
    mVK.get(),
    mVKInstance,
    mDevice,
    mPhysicalDevice,
    mQueue,
    mQueueFamilyIndex,
    mAllocator);
}

OpenXRVulkanKneeboard::~OpenXRVulkanKneeboard() {
  TraceLoggingWrite(gTraceProvider, "~OpenXRVulkanKneeboard()");
  this->WaitForAllFences();
  this->OnMirrorConsumerInactive();
}

XrSwapchain OpenXRVulkanKneeboard::CreateSwapchain(
  XrSession session,
  const PixelSize& size) {
  // Drain any in-flight command buffers before reallocating/reusing them for a resized swapchain.
  this->WaitForAllFences();

  static_assert(SHM::SHARED_TEXTURE_PIXEL_FORMAT == DXGI_FORMAT_B8G8R8A8_UNORM);
  const auto vkImageFormat = VK_FORMAT_B8G8R8A8_SRGB;
  const auto vkImageViewFormat = VK_FORMAT_B8G8R8A8_UNORM;
  XrSwapchainCreateInfo swapchainInfo {
    .type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
    .usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT
      | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT
      | XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT
      | XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT,
    .format = vkImageFormat,
    .sampleCount = 1,
    .width = size.mWidth,
    .height = size.mHeight,
    .faceCount = 1,
    .arraySize = 1,
    .mipCount = 1,
  };

  auto oxr = this->GetOpenXR();

  XrSwapchain swapchain {nullptr};
  {
    const auto ret =
      oxr->xrCreateSwapchain(session, &swapchainInfo, &swapchain);
    if (XR_FAILED(ret)) {
      dprint("next->xrCreateSwapchain failed: {}", ret);
      return nullptr;
    }
  }

  uint32_t imageCount = 0;
  {
    const auto res =
      oxr->xrEnumerateSwapchainImages(swapchain, 0, &imageCount, nullptr);
    if (XR_FAILED(res) || imageCount == 0) {
      dprint("No images in swapchain: {}", res);
      return nullptr;
    }
  }

  dprint("{} images in swapchain", imageCount);

  std::vector<XrSwapchainImageVulkanKHR> images;
  images.resize(
    imageCount,
    XrSwapchainImageVulkanKHR {
      .type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR,
    });
  {
    const auto res = oxr->xrEnumerateSwapchainImages(
      swapchain,
      imageCount,
      &imageCount,
      reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
    if (XR_FAILED(res)) {
      dprint("Failed to enumerate images in swapchain: {}", res);
      oxr->xrDestroySwapchain(swapchain);
      return nullptr;
    }
  }

  if (images.at(0).type != XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR) {
    dprint("Swap chain is not a Vulkan swapchain");
    VDXROVR_BREAK;
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  if (imageCount > mCommandBuffers.size()) {
    const auto oldLength = mCommandBuffers.size();
    VkCommandBufferAllocateInfo allocInfo {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = mCommandPool.get(),
      .commandBufferCount = static_cast<uint32_t>(imageCount - oldLength),
    };
    mCommandBuffers.resize(imageCount);
    check_vkresult(mVK->AllocateCommandBuffers(
      mDevice, &allocInfo, &mCommandBuffers.at(oldLength)));
  }

  VkImageViewCreateInfo viewCreateInfo {
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = vkImageViewFormat,
    .subresourceRange =
      VkImageSubresourceRange {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .levelCount = 1,
        .layerCount = 1,
      },
  };
  VkFenceCreateInfo fenceCreateInfo {
    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    .flags = VK_FENCE_CREATE_SIGNALED_BIT,
  };

  std::vector<SwapchainBufferResources> buffers;
  for (auto& xrImage: images) {
    viewCreateInfo.image = xrImage.image;
    buffers.push_back(
      SwapchainBufferResources {
        .mImage = xrImage.image,
        .mImageView =
          mVK->make_unique<VkImageView>(mDevice, &viewCreateInfo, mAllocator),
        .mCompletionFence =
          mVK->make_unique<VkFence>(mDevice, &fenceCreateInfo, mAllocator),
        .mCommandBuffer = mCommandBuffers.at(buffers.size()),
      });
  }
  mSwapchainResources[VRMirrorHandleToUInt64(swapchain)] = {
    swapchain, std::move(buffers), size};

  return swapchain;
}

void OpenXRVulkanKneeboard::ReleaseSwapchainResources(XrSwapchain swapchain) {
  const auto key = VRMirrorHandleToUInt64(swapchain);
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    mDestroyedSwapchainKeys.push_back(key);
  }
  if (!mSwapchainResources.contains(key)) {
    return;
  }

  this->WaitForAllFences();

  mSwapchainResources.erase(key);
}

void OpenXRVulkanKneeboard::WaitForAllFences() {
  std::vector<VkFence> fences;
  for (const auto& [key, sr]: mSwapchainResources) {
    for (const auto& buffer: sr.mBufferResources) {
      fences.push_back(buffer.mCompletionFence.get());
    }
  }
  for (const auto& slot : mMirrorSlots) {
    if (slot.mFence && slot.mPending) {
      fences.push_back(slot.mFence.get());
    }
  }
  if (!fences.empty()) {
    mVK->WaitForFences(
      mDevice,
      static_cast<uint32_t>(fences.size()),
      fences.data(),
      VK_TRUE,
      1000000000ull);
  }
}

void OpenXRVulkanKneeboard::RenderLayers(
  XrSwapchain swapchain,
  uint32_t swapchainIndex,
  SHM::Frame rawFrame,
  const std::span<SHM::LayerSprite>& layers) {
  VDXROVR_TraceLoggingScope("OpenXRVulkanKneeboard::RenderLayers()");

  const auto srIt = mSwapchainResources.find(VRMirrorHandleToUInt64(swapchain));
  if (srIt == mSwapchainResources.end()) [[unlikely]] {
    dprint.Warning("OpenXRVulkanKneeboard::RenderLayers(): unknown swapchain, skipping");
    return;
  }

  const auto& sr = srIt->second;
  if (swapchainIndex >= sr.mBufferResources.size()) [[unlikely]] {
    return;
  }
  const auto& br = sr.mBufferResources.at(swapchainIndex);

  // Map SHM frame before beginning Vulkan command buffer / SpriteBatch so any
  // transient SHM resize exception leaves GPU state completely clean.
  auto frame = mSHM->Map(std::move(rawFrame));

  auto dest = br.mImageView.get();
  auto cb = br.mCommandBuffer;

  const VkCommandBufferBeginInfo beginInfo {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  check_vkresult(mVK->BeginCommandBuffer(cb, &beginInfo));
  mSpriteBatch->Begin(cb, dest, sr.mDimensions);
  mSpriteBatch->Clear();
  const auto baseTint = frame.mConfig.mTint;

  for (const auto& layer: layers) {
    const Vulkan::Color layerTint {
      baseTint[0] * layer.mOpacity,
      baseTint[1] * layer.mOpacity,
      baseTint[2] * layer.mOpacity,
      baseTint[3] * layer.mOpacity,
    };
    mSpriteBatch->Draw(
      frame.mImageView,
      frame.mDimensions,
      layer.mSourceRect,
      layer.mDestRect,
      layerTint);
  }

  mSpriteBatch->End();
  check_vkresult(mVK->EndCommandBuffer(cb));

  const auto fence = br.mCompletionFence.get();
  check_vkresult(mVK->ResetFences(mDevice, 1, &fence));

  const VkSemaphore waitSemaphores[] {frame.mSemaphore};
  const uint64_t waitSemaphoreValues[] {frame.mSemaphoreIn};

  const VkTimelineSemaphoreSubmitInfoKHR semaphoreInfo {
    .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR,
    .waitSemaphoreValueCount = std::size(waitSemaphoreValues),
    .pWaitSemaphoreValues = waitSemaphoreValues,
  };

  const VkPipelineStageFlags semaphoreStages {
    VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT};

  const VkSubmitInfo submitInfo {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .pNext = &semaphoreInfo,
    .waitSemaphoreCount = std::size(waitSemaphores),
    .pWaitSemaphores = waitSemaphores,
    .pWaitDstStageMask = &semaphoreStages,
    .commandBufferCount = 1,
    .pCommandBuffers = &cb,
  };
  check_vkresult(mVK->QueueSubmit(mQueue, 1, &submitInfo, fence));
}

void OpenXRVulkanKneeboard::OnAppSwapchainCreated(
  const XrSwapchain swapchain,
  const XrSwapchainCreateInfo& createInfo) {
  if (!swapchain) {
    return;
  }
  if ((createInfo.createFlags & XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT) != 0u) {
    return;
  }
  if (
    (createInfo.usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0u
    && (createInfo.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) == 0u) {
    return;
  }

  TrackedAppSwapchain tracked {};
  tracked.mSwapchain = swapchain;
  tracked.mWidth = createInfo.width;
  tracked.mHeight = createInfo.height;
  tracked.mArraySize = (std::max)(1u, createInfo.arraySize);
  tracked.mSampleCount = (std::max)(1u, createInfo.sampleCount);
  tracked.mFormat = static_cast<VkFormat>(createInfo.format);
  if ((createInfo.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) != 0u) {
    tracked.mExpectedLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  } else if ((createInfo.usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT) != 0u) {
    tracked.mExpectedLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  } else {
    tracked.mExpectedLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains[VRMirrorHandleToUInt64(swapchain)] = std::move(tracked);
}

void OpenXRVulkanKneeboard::OnAppSwapchainDestroyed(const XrSwapchain swapchain) {
  const uint64_t scKey = VRMirrorHandleToUInt64(swapchain);
  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains.erase(scKey);
  if (mDestroyedSwapchainKeys.size() < 256u) {
    mDestroyedSwapchainKeys.push_back(scKey);
  }
}

void OpenXRVulkanKneeboard::OnAppSwapchainImageAcquired(
  const XrSwapchain swapchain,
  const uint32_t imageIndex) {
  if (!swapchain) {
    return;
  }
  std::scoped_lock lock(mAppSwapchainsMutex);
  const auto key = VRMirrorHandleToUInt64(swapchain);
  auto& entry = mAppSwapchains[key];
  entry.mSwapchain = swapchain;
  entry.mAcquiredQueue.push_back(imageIndex);
  if (entry.mAcquiredQueue.size() > 16u) {
    entry.mAcquiredQueue.pop_front();
  }
}

void OpenXRVulkanKneeboard::OnAppSwapchainImageReleased(
  const XrSwapchain swapchain) {
  if (!swapchain) {
    return;
  }
  std::scoped_lock lock(mAppSwapchainsMutex);
  if (auto it = mAppSwapchains.find(VRMirrorHandleToUInt64(swapchain));
      it != mAppSwapchains.end()) {
    if (!it->second.mAcquiredQueue.empty()) {
      it->second.mLastReleasedIndex = it->second.mAcquiredQueue.front();
      it->second.mAcquiredQueue.pop_front();
      it->second.mHasReleased = true;
      it->second.mLastReleaseEpoch = mEndFrameEpoch;
      ++it->second.mReleaseGeneration;
    }
  }
}

void OpenXRVulkanKneeboard::OnEndFrameComplete() noexcept {
  std::scoped_lock lock(mAppSwapchainsMutex);
  ++mEndFrameEpoch;
}

void OpenXRVulkanKneeboard::EnsureSwapchainImagesEnumerated(
  const XrSwapchain swapchain) noexcept {
  if (!swapchain) {
    return;
  }
  const auto key = VRMirrorHandleToUInt64(swapchain);
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    const auto it = mAppSwapchains.find(key);
    if (it != mAppSwapchains.end() && it->second.mEnumerated) {
      return;
    }
  }

  auto oxr = this->GetOpenXR();
  if (!oxr) {
    return;
  }
  uint32_t imageCount = 0u;
  if (
    XR_FAILED(oxr->xrEnumerateSwapchainImages(swapchain, 0u, &imageCount, nullptr))
    || imageCount == 0u) {
    return;
  }
  std::vector<XrSwapchainImageVulkanKHR> images(
    imageCount,
    XrSwapchainImageVulkanKHR {.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
  if (XR_FAILED(oxr->xrEnumerateSwapchainImages(
        swapchain,
        imageCount,
        &imageCount,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
    return;
  }

  std::vector<VkImage> vkImages;
  vkImages.reserve(imageCount);
  for (const auto& img : images) {
    vkImages.push_back(img.image);
  }

  std::scoped_lock lock(mAppSwapchainsMutex);
  auto& entry = mAppSwapchains[key];
  entry.mSwapchain = swapchain;
  entry.mImages = std::move(vkImages);
  entry.mEnumerated = true;
}

void OpenXRVulkanKneeboard::OnMirrorConsumerInactive() {
  if (mVK && mDevice) {
    std::vector<VkFence> fences;
    for (const auto& slot : mMirrorSlots) {
      if (slot.mFence && slot.mPending) {
        fences.push_back(slot.mFence.get());
      }
    }
    if (!fences.empty()) {
      mVK->WaitForFences(
        mDevice,
        static_cast<uint32_t>(fences.size()),
        fences.data(),
        VK_TRUE,
        1000000000ull);
    }
  }
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    for (auto& [_, sc] : mAppSwapchains) {
      sc.mImages.clear();
      sc.mEnumerated = false;
    }
    mDestroyedSwapchainKeys.clear();
  }
  for (auto& slot : mMirrorSlots) {
    slot = {};
  }
  mMirrorCommandPool.reset();
  mMirrorSlotHead = 0u;
  mLastMirrorSubmitMs = 0u;
  mMirrorBusyUntilMs = 0u;
  mLastProjBgra.clear();
  mLastProjWidth = 0u;
  mLastProjHeight = 0u;
  mLastProjTimestampMs = 0u;
  mQuadCpuCache.clear();
  mOvlProjCpuCache = {};
}

uint32_t OpenXRVulkanKneeboard::FindMemoryType(
  const uint32_t typeBits,
  const VkMemoryPropertyFlags requiredFlags) const noexcept {
  VkPhysicalDeviceMemoryProperties memProps {};
  mVK->GetPhysicalDeviceMemoryProperties(mPhysicalDevice, &memProps);
  for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
    if (
      (typeBits & (1u << i)) != 0u
      && (memProps.memoryTypes[i].propertyFlags & requiredFlags) == requiredFlags) {
      return i;
    }
  }
  return ~(0u);
}

bool OpenXRVulkanKneeboard::EnsureMirrorSlot(
  MirrorVulkanSlot& slot,
  const uint32_t width,
  const uint32_t height) noexcept {
  if (
    slot.mBlitImage && slot.mReadbackBuffer && slot.mFence
    && static_cast<bool>(slot.mCmdBuffer) && slot.mWidth == width
    && slot.mHeight == height) {
    return true;
  }

  try {
    if (!mMirrorCommandPool) {
      VkCommandPoolCreateInfo poolInfo {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
          | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = mQueueFamilyIndex,
      };
      mMirrorCommandPool =
        mVK->make_unique<VkCommandPool>(mDevice, &poolInfo, mAllocator);
    }

    if (!slot.mCmdBuffer) {
      VkCommandBufferAllocateInfo allocInfo {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = mMirrorCommandPool.get(),
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
      };
      if (mVK->AllocateCommandBuffers(mDevice, &allocInfo, &slot.mCmdBuffer) != VK_SUCCESS) {
        return false;
      }
    }

    if (!slot.mFence) {
      VkFenceCreateInfo fenceInfo {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
      };
      slot.mFence = mVK->make_unique<VkFence>(mDevice, &fenceInfo, mAllocator);
    }

    slot.mBlitImage.reset();
    slot.mBlitMemory.reset();
    slot.mReadbackBuffer.reset();
    slot.mReadbackMemory.reset();
    slot.mBlitImageRight.reset();
    slot.mBlitMemoryRight.reset();
    slot.mReadbackBufferRight.reset();
    slot.mReadbackMemoryRight.reset();
    slot.mOvlProjBlitImage.reset();
    slot.mOvlProjBlitMemory.reset();
    slot.mOvlProjReadbackBuffer.reset();
    slot.mOvlProjReadbackMemory.reset();
    slot.mOvlProjValid = false;
    slot.mBlendedFrame = false;

    VkImageCreateInfo imgInfo {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_B8G8R8A8_UNORM,
      .extent = {width, height, 1u},
      .mipLevels = 1u,
      .arrayLayers = 1u,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    slot.mBlitImage = mVK->make_unique<VkImage>(mDevice, &imgInfo, mAllocator);

    VkMemoryRequirements imgReq {};
    mVK->GetImageMemoryRequirements(mDevice, slot.mBlitImage.get(), &imgReq);
    const uint32_t imgMemType =
      this->FindMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imgMemType == ~(0u)) {
      return false;
    }
    VkMemoryAllocateInfo imgAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = imgReq.size,
      .memoryTypeIndex = imgMemType,
    };
    slot.mBlitMemory =
      mVK->make_unique<VkDeviceMemory>(mDevice, &imgAlloc, mAllocator);
    VkBindImageMemoryInfo bindImg {
      .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
      .image = slot.mBlitImage.get(),
      .memory = slot.mBlitMemory.get(),
      .memoryOffset = 0u,
    };
    if (mVK->BindImageMemory2KHR(mDevice, 1u, &bindImg) != VK_SUCCESS) {
      return false;
    }

    const VkDeviceSize bufBytes =
      static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * 4u;
    VkBufferCreateInfo bufInfo {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = bufBytes,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    slot.mReadbackBuffer =
      mVK->make_unique<VkBuffer>(mDevice, &bufInfo, mAllocator);

    VkMemoryRequirements bufReq {};
    mVK->GetBufferMemoryRequirements(mDevice, slot.mReadbackBuffer.get(), &bufReq);
    uint32_t bufMemType = this->FindMemoryType(
      bufReq.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bufMemType == ~(0u)) {
      bufMemType = this->FindMemoryType(
        bufReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (bufMemType == ~(0u)) {
      return false;
    }
    VkMemoryAllocateInfo bufAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bufReq.size,
      .memoryTypeIndex = bufMemType,
    };
    slot.mReadbackMemory =
      mVK->make_unique<VkDeviceMemory>(mDevice, &bufAlloc, mAllocator);
    if (mVK->BindBufferMemory(
          mDevice, slot.mReadbackBuffer.get(), slot.mReadbackMemory.get(), 0u)
        != VK_SUCCESS) {
      return false;
    }

    slot.mWidth = width;
    slot.mHeight = height;
    slot.mPending = false;
    return true;
  } catch (...) {
    return false;
  }
}

bool OpenXRVulkanKneeboard::EnsureMirrorSlotRight(
  MirrorVulkanSlot& slot,
  const uint32_t width,
  const uint32_t height) noexcept {
  if (
    slot.mBlitImageRight && slot.mReadbackBufferRight
    && slot.mReadbackMemoryRight && slot.mWidth == width
    && slot.mHeight == height) {
    return true;
  }
  try {
    slot.mBlitImageRight.reset();
    slot.mBlitMemoryRight.reset();
    slot.mReadbackBufferRight.reset();
    slot.mReadbackMemoryRight.reset();

    VkImageCreateInfo imgInfo {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_B8G8R8A8_UNORM,
      .extent = {width, height, 1u},
      .mipLevels = 1u,
      .arrayLayers = 1u,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    slot.mBlitImageRight =
      mVK->make_unique<VkImage>(mDevice, &imgInfo, mAllocator);

    VkMemoryRequirements imgReq {};
    mVK->GetImageMemoryRequirements(mDevice, slot.mBlitImageRight.get(), &imgReq);
    const uint32_t imgMemType =
      this->FindMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imgMemType == ~(0u)) {
      return false;
    }
    VkMemoryAllocateInfo imgAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = imgReq.size,
      .memoryTypeIndex = imgMemType,
    };
    slot.mBlitMemoryRight =
      mVK->make_unique<VkDeviceMemory>(mDevice, &imgAlloc, mAllocator);
    VkBindImageMemoryInfo bindImg {
      .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
      .image = slot.mBlitImageRight.get(),
      .memory = slot.mBlitMemoryRight.get(),
      .memoryOffset = 0u,
    };
    if (mVK->BindImageMemory2KHR(mDevice, 1u, &bindImg) != VK_SUCCESS) {
      return false;
    }

    const VkDeviceSize bufBytes =
      static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * 4u;
    VkBufferCreateInfo bufInfo {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = bufBytes,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    slot.mReadbackBufferRight =
      mVK->make_unique<VkBuffer>(mDevice, &bufInfo, mAllocator);

    VkMemoryRequirements bufReq {};
    mVK->GetBufferMemoryRequirements(
      mDevice, slot.mReadbackBufferRight.get(), &bufReq);
    uint32_t bufMemType = this->FindMemoryType(
      bufReq.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bufMemType == ~(0u)) {
      bufMemType = this->FindMemoryType(
        bufReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (bufMemType == ~(0u)) {
      return false;
    }
    VkMemoryAllocateInfo bufAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bufReq.size,
      .memoryTypeIndex = bufMemType,
    };
    slot.mReadbackMemoryRight =
      mVK->make_unique<VkDeviceMemory>(mDevice, &bufAlloc, mAllocator);
    if (mVK->BindBufferMemory(
          mDevice,
          slot.mReadbackBufferRight.get(),
          slot.mReadbackMemoryRight.get(),
          0u)
        != VK_SUCCESS) {
      return false;
    }
    return true;
  } catch (...) {
    return false;
  }
}

namespace {

bool TryVkFormatToQuadPixelFormat(
  const VkFormat fmt,
  OpenXRMirror::QuadPixelFormat& outFormat,
  uint32_t& outBytesPerPixel) noexcept {
  switch (fmt) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
      outFormat = OpenXRMirror::QuadPixelFormat::BGRA8;
      outBytesPerPixel = 4u;
      return true;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
      outFormat = OpenXRMirror::QuadPixelFormat::RGBA8;
      outBytesPerPixel = 4u;
      return true;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      outFormat = OpenXRMirror::QuadPixelFormat::R10G10B10A2;
      outBytesPerPixel = 4u;
      return true;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      outFormat = OpenXRMirror::QuadPixelFormat::RGBA16F;
      outBytesPerPixel = 8u;
      return true;
    default:
      return false;
  }
}

uint64_t MakeVkQuadCacheKey(const uint64_t scKey, const uint32_t arrayLayer) noexcept {
  return scKey ^ (static_cast<uint64_t>(arrayLayer + 1u) * 0x9E3779B97F4A7C15ull);
}

}// namespace

bool OpenXRVulkanKneeboard::EnsureMirrorSlotOvlProj(
  MirrorVulkanSlot& slot,
  const uint32_t width,
  const uint32_t height) noexcept {
  if (!mVK || !mDevice || width == 0u || height == 0u) {
    return false;
  }
  if (
    slot.mOvlProjBlitImage && slot.mOvlProjReadbackBuffer
    && slot.mWidth == width && slot.mHeight == height) {
    return true;
  }
  try {
    slot.mOvlProjBlitImage.reset();
    slot.mOvlProjBlitMemory.reset();
    slot.mOvlProjReadbackBuffer.reset();
    slot.mOvlProjReadbackMemory.reset();

    VkImageCreateInfo imgInfo {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_B8G8R8A8_UNORM,
      .extent = {width, height, 1u},
      .mipLevels = 1u,
      .arrayLayers = 1u,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    slot.mOvlProjBlitImage = mVK->make_unique<VkImage>(mDevice, &imgInfo, mAllocator);

    VkMemoryRequirements imgReq {};
    mVK->GetImageMemoryRequirements(mDevice, slot.mOvlProjBlitImage.get(), &imgReq);
    const uint32_t imgMemType =
      this->FindMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imgMemType == ~(0u)) {
      slot.mOvlProjBlitImage.reset();
      return false;
    }
    VkMemoryAllocateInfo imgAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = imgReq.size,
      .memoryTypeIndex = imgMemType,
    };
    slot.mOvlProjBlitMemory =
      mVK->make_unique<VkDeviceMemory>(mDevice, &imgAlloc, mAllocator);
    VkBindImageMemoryInfo bindImg {
      .sType = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
      .image = slot.mOvlProjBlitImage.get(),
      .memory = slot.mOvlProjBlitMemory.get(),
      .memoryOffset = 0u,
    };
    if (mVK->BindImageMemory2KHR(mDevice, 1u, &bindImg) != VK_SUCCESS) {
      slot.mOvlProjBlitImage.reset();
      slot.mOvlProjBlitMemory.reset();
      return false;
    }

    const VkDeviceSize bufBytes =
      static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * 4u;
    VkBufferCreateInfo bufInfo {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = bufBytes,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    slot.mOvlProjReadbackBuffer =
      mVK->make_unique<VkBuffer>(mDevice, &bufInfo, mAllocator);

    VkMemoryRequirements bufReq {};
    mVK->GetBufferMemoryRequirements(
      mDevice, slot.mOvlProjReadbackBuffer.get(), &bufReq);
    uint32_t bufMemType = this->FindMemoryType(
      bufReq.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bufMemType == ~(0u)) {
      bufMemType = this->FindMemoryType(
        bufReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (bufMemType == ~(0u)) {
      slot.mOvlProjBlitImage.reset();
      slot.mOvlProjBlitMemory.reset();
      slot.mOvlProjReadbackBuffer.reset();
      return false;
    }
    VkMemoryAllocateInfo bufAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bufReq.size,
      .memoryTypeIndex = bufMemType,
    };
    slot.mOvlProjReadbackMemory =
      mVK->make_unique<VkDeviceMemory>(mDevice, &bufAlloc, mAllocator);
    if (mVK->BindBufferMemory(
          mDevice,
          slot.mOvlProjReadbackBuffer.get(),
          slot.mOvlProjReadbackMemory.get(),
          0u)
        != VK_SUCCESS) {
      slot.mOvlProjBlitImage.reset();
      slot.mOvlProjBlitMemory.reset();
      slot.mOvlProjReadbackBuffer.reset();
      slot.mOvlProjReadbackMemory.reset();
      return false;
    }
    return true;
  } catch (...) {
    slot.mOvlProjBlitImage.reset();
    slot.mOvlProjBlitMemory.reset();
    slot.mOvlProjReadbackBuffer.reset();
    slot.mOvlProjReadbackMemory.reset();
    return false;
  }
}

bool OpenXRVulkanKneeboard::EnsureMirrorSlotQuadBuffer(
  QuadReadbackEntry& entry,
  const uint64_t requiredBytes) noexcept {
  if (!mVK || !mDevice || requiredBytes == 0u) {
    return false;
  }
  if (entry.mBuffer && entry.mMemory && entry.mBufferBytes >= requiredBytes) {
    return true;
  }
  try {
    entry.mBuffer.reset();
    entry.mMemory.reset();
    entry.mBufferBytes = 0u;

    VkBufferCreateInfo bufInfo {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = static_cast<VkDeviceSize>(requiredBytes),
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    entry.mBuffer = mVK->make_unique<VkBuffer>(mDevice, &bufInfo, mAllocator);

    VkMemoryRequirements bufReq {};
    mVK->GetBufferMemoryRequirements(mDevice, entry.mBuffer.get(), &bufReq);
    uint32_t bufMemType = this->FindMemoryType(
      bufReq.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bufMemType == ~(0u)) {
      bufMemType = this->FindMemoryType(
        bufReq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (bufMemType == ~(0u)) {
      entry.mBuffer.reset();
      return false;
    }
    VkMemoryAllocateInfo bufAlloc {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bufReq.size,
      .memoryTypeIndex = bufMemType,
    };
    entry.mMemory = mVK->make_unique<VkDeviceMemory>(mDevice, &bufAlloc, mAllocator);
    if (mVK->BindBufferMemory(mDevice, entry.mBuffer.get(), entry.mMemory.get(), 0u)
        != VK_SUCCESS) {
      entry.mBuffer.reset();
      entry.mMemory.reset();
      return false;
    }
    entry.mBufferBytes = requiredBytes;
    return true;
  } catch (...) {
    entry.mBuffer.reset();
    entry.mMemory.reset();
    entry.mBufferBytes = 0u;
    return false;
  }
}

bool OpenXRVulkanKneeboard::CaptureMirrorFrame(
  const OpenXRMirror::CaptureRequest& request,
  std::vector<uint8_t>& outBgra,
  uint32_t& outWidth,
  uint32_t& outHeight,
  uint32_t& outSourceWidth,
  uint32_t& outSourceHeight) {
  outWidth = 0u;
  outHeight = 0u;
  outSourceWidth = 0u;
  outSourceHeight = 0u;

  if (!mVK || !mVK->CmdCopyImageToBuffer || !mVK->GetFenceStatus) {
    return false;
  }

  // Drain deferred cache evictions on the render thread before touching CPU caches.
  {
    std::vector<uint64_t> deadKeys;
    {
      std::scoped_lock lock(mAppSwapchainsMutex);
      deadKeys.swap(mDestroyedSwapchainKeys);
    }
    for (const uint64_t deadKey : deadKeys) {
      for (auto it = mQuadCpuCache.begin(); it != mQuadCpuCache.end();) {
        if (it->second.mSwapchainKey == deadKey) {
          it = mQuadCpuCache.erase(it);
        } else {
          ++it;
        }
      }
      if (mOvlProjCpuCache.mSwapchainKey == deadKey) {
        mOvlProjCpuCache = {};
      }
    }
  }

  if (request.mHasProjection) {
    if (static_cast<bool>(request.mLeftSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(request.mLeftSwapchain);
    }
    if (
      static_cast<bool>(request.mRightSwapchain)
      && VRMirrorHandleToUInt64(request.mRightSwapchain)
        != VRMirrorHandleToUInt64(request.mLeftSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(request.mRightSwapchain);
    }
  }
  if (request.mHasOverlayProjection) {
    if (static_cast<bool>(request.mOvlProjLeftSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(request.mOvlProjLeftSwapchain);
    }
    if (
      static_cast<bool>(request.mOvlProjRightSwapchain)
      && VRMirrorHandleToUInt64(request.mOvlProjRightSwapchain)
        != VRMirrorHandleToUInt64(request.mOvlProjLeftSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(request.mOvlProjRightSwapchain);
    }
  }
  for (uint32_t qi = 0u; qi < request.mOverlayQuadCount; ++qi) {
    const auto& quad = request.mOverlayQuads[qi];
    if (!quad.mIsOwnOverlay && static_cast<bool>(quad.mSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(quad.mSwapchain);
    }
  }

  struct AppImgInfo {
    VkImage mImage {VK_NULL_HANDLE};
    uint64_t mSwapchainKey {0};
    uint64_t mReleaseGeneration {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mArraySize {1};
    uint32_t mSamples {1};
    VkFormat mFormat {VK_FORMAT_UNDEFINED};
    VkImageLayout mExpectedLayout {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    bool mIsFreshThisEpoch {false};
  };

  const auto isIndexAcquired = [](const TrackedAppSwapchain& sc, const uint32_t idx) noexcept {
    for (const uint32_t q : sc.mAcquiredQueue) {
      if (q == idx) {
        return true;
      }
    }
    return false;
  };

  const auto lookupImage = [&](const XrSwapchain sc, const uint64_t currentEpoch, AppImgInfo& outInfo) {
    outInfo = {};
    if (!static_cast<bool>(sc)) {
      return;
    }
    const uint64_t scKey = VRMirrorHandleToUInt64(sc);
    const auto it = mAppSwapchains.find(scKey);
    if (it != mAppSwapchains.end() && !it->second.mImages.empty() && it->second.mHasReleased) {
      const uint32_t idx = it->second.mLastReleasedIndex;
      if (idx < it->second.mImages.size()) {
        outInfo.mImage = it->second.mImages[idx];
        outInfo.mSwapchainKey = scKey;
        outInfo.mReleaseGeneration = it->second.mReleaseGeneration;
        outInfo.mWidth = it->second.mWidth;
        outInfo.mHeight = it->second.mHeight;
        outInfo.mArraySize = (std::max)(1u, it->second.mArraySize);
        outInfo.mSamples = it->second.mSampleCount;
        outInfo.mFormat = it->second.mFormat;
        outInfo.mExpectedLayout = it->second.mExpectedLayout;
        outInfo.mIsFreshThisEpoch =
          (it->second.mLastReleaseEpoch == currentEpoch)
          && !isIndexAcquired(it->second, idx);
      }
    }
  };

  struct PendingVkQuadSource {
    VkImage mImage {VK_NULL_HANDLE};
    uint64_t mCacheKey {0};
    uint64_t mSwapchainKey {0};
    uint64_t mReleaseGeneration {0};
    uint32_t mArrayLayer {0};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    VkImageLayout mExpectedLayout {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    uint32_t mBytesPerPixel {4};
  };

  AppImgInfo leftInfo {};
  AppImgInfo rightInfo {};
  AppImgInfo ovlProjLeftInfo {};
  AppImgInfo ovlProjRightInfo {};

  std::array<OpenXRMirror::OverlayQuad, OpenXRMirror::kMaxOverlayQuads> resolvedQuads =
    request.mOverlayQuads;
  const uint32_t quadCount = request.mOverlayQuadCount;
  std::array<PendingVkQuadSource, OpenXRMirror::kMaxQuadTextures> quadSources {};
  uint32_t quadSourceCount = 0u;
  bool hasUncachedFreshUi = false;
  bool hasAnyCachedQuad = false;

  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    const uint64_t currentEpoch = mEndFrameEpoch;
    if (request.mHasProjection) {
      lookupImage(request.mLeftSwapchain, currentEpoch, leftInfo);
      if (static_cast<bool>(request.mRightSwapchain)) {
        lookupImage(request.mRightSwapchain, currentEpoch, rightInfo);
      }
    }
    if (request.mHasOverlayProjection) {
      lookupImage(request.mOvlProjLeftSwapchain, currentEpoch, ovlProjLeftInfo);
      if (static_cast<bool>(request.mOvlProjRightSwapchain)) {
        lookupImage(request.mOvlProjRightSwapchain, currentEpoch, ovlProjRightInfo);
      }
    }

    for (uint32_t qi = 0u; qi < quadCount; ++qi) {
      resolvedQuads[qi].mTextureIndex = 0xFFu;
      VkImage qImg {VK_NULL_HANDLE};
      uint64_t qCacheKey = 0u;
      uint64_t qScKey = 0u;
      uint64_t qGen = 0u;
      uint32_t qW = 0u;
      uint32_t qH = 0u;
      uint32_t qLayer = 0u;
      VkFormat qFmt = VK_FORMAT_B8G8R8A8_UNORM;
      VkImageLayout qLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

      if (resolvedQuads[qi].mIsOwnOverlay) {
        const auto ovlIt = mSwapchainResources.find(
          VRMirrorHandleToUInt64(request.mOverlaySwapchain));
        if (
          request.mHasOverlay && request.mShowOverlays
          && ovlIt != mSwapchainResources.end()
          && request.mOverlayImageIndex < ovlIt->second.mBufferResources.size()) {
          qImg = ovlIt->second.mBufferResources[request.mOverlayImageIndex].mImage;
          qW = ovlIt->second.mDimensions.mWidth;
          qH = ovlIt->second.mDimensions.mHeight;
          qLayer = 0u;
          qFmt = VK_FORMAT_B8G8R8A8_UNORM;
          qLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
      } else {
        AppImgInfo info {};
        lookupImage(resolvedQuads[qi].mSwapchain, currentEpoch, info);
        qLayer = resolvedQuads[qi].mArrayIndex;
        qScKey = VRMirrorHandleToUInt64(resolvedQuads[qi].mSwapchain);
        qCacheKey = MakeVkQuadCacheKey(qScKey, qLayer);
        const auto cacheIt = mQuadCpuCache.find(qCacheKey);
        const bool haveCached = (cacheIt != mQuadCpuCache.end() && !cacheIt->second.mData.empty());
        if (haveCached) {
          hasAnyCachedQuad = true;
        }
        // Strict OpenXR Vulkan rule: ONLY transition/read back an app swapchain image
        // on the exact xrEndFrame epoch in which it was freshly released and is not
        // currently re-acquired. Static/non-released UI layers are composited from CPU
        // cache with zero GPU barriers so we never race with VDXR or corrupt layouts.
        if (
          info.mIsFreshThisEpoch && static_cast<bool>(info.mImage)
          && info.mSamples <= 1u && info.mWidth > 0u && info.mHeight > 0u
          && qLayer < info.mArraySize) {
          OpenXRMirror::QuadPixelFormat checkFmt = OpenXRMirror::QuadPixelFormat::BGRA8;
          uint32_t checkBpp = 4u;
          if (TryVkFormatToQuadPixelFormat(info.mFormat, checkFmt, checkBpp)) {
            if (!haveCached || cacheIt->second.mGeneration != info.mReleaseGeneration) {
              qImg = info.mImage;
              qW = info.mWidth;
              qH = info.mHeight;
              qFmt = info.mFormat;
              qLayout = info.mExpectedLayout;
              qGen = info.mReleaseGeneration;
              // Only bypass the 16ms throttle once on first sight of an uncached swapchain
              // so animated 90/120 Hz HUD layers never bypass the mirror FPS cap.
              if (!haveCached) {
                hasUncachedFreshUi = true;
              }
            }
          }
        }
      }

      if (!static_cast<bool>(qImg) || qW == 0u || qH == 0u) {
        continue;
      }

      OpenXRMirror::QuadPixelFormat pixFmt = OpenXRMirror::QuadPixelFormat::BGRA8;
      uint32_t bpp = 4u;
      if (!TryVkFormatToQuadPixelFormat(qFmt, pixFmt, bpp)) {
        continue;
      }

      const uint64_t qImgKey = VRMirrorHandleToUInt64(qImg);
      uint8_t foundIdx = 0xFFu;
      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (
          VRMirrorHandleToUInt64(quadSources[ti].mImage) == qImgKey
          && quadSources[ti].mArrayLayer == qLayer) {
          foundIdx = static_cast<uint8_t>(ti);
          break;
        }
      }
      if (foundIdx == 0xFFu && quadSourceCount < OpenXRMirror::kMaxQuadTextures) {
        quadSources[quadSourceCount] = PendingVkQuadSource {
          .mImage = qImg,
          .mCacheKey = qCacheKey,
          .mSwapchainKey = qScKey,
          .mReleaseGeneration = qGen,
          .mArrayLayer = qLayer,
          .mWidth = qW,
          .mHeight = qH,
          .mExpectedLayout = qLayout,
          .mPixelFormat = pixFmt,
          .mBytesPerPixel = bpp,
        };
        foundIdx = static_cast<uint8_t>(quadSourceCount++);
      }
      resolvedQuads[qi].mTextureIndex = foundIdx;
    }
  }

  const uint64_t nowMs = GetTickCount64();

  const bool leftFreshProj =
    leftInfo.mIsFreshThisEpoch && static_cast<bool>(leftInfo.mImage)
    && leftInfo.mSamples <= 1u && leftInfo.mWidth > 0u && leftInfo.mHeight > 0u
    && request.mLeftArrayIndex < leftInfo.mArraySize;
  const bool rightFreshProj =
    rightInfo.mIsFreshThisEpoch && static_cast<bool>(rightInfo.mImage)
    && rightInfo.mSamples <= 1u && rightInfo.mWidth > 0u && rightInfo.mHeight > 0u
    && request.mRightArrayIndex < rightInfo.mArraySize;

  if (!rightFreshProj && leftFreshProj) {
    rightInfo = leftInfo;
  }
  const bool hasProjImg = leftFreshProj;
  const bool hasValidRight = hasProjImg && (rightFreshProj || leftFreshProj);
  const bool isBlended =
    hasProjImg && IsVRMirrorBlendedEyeMode(request.mEyeMode) && hasValidRight;
  const bool isBoth =
    hasProjImg && IsVRMirrorDualEyeMode(request.mEyeMode) && hasValidRight;
  const bool useRight = (request.mEyeMode == VRMirrorEyeMode::Right);
  const AppImgInfo& primaryInfo = useRight ? rightInfo : leftInfo;
  const uint32_t eyeSlice =
    useRight ? request.mRightArrayIndex : request.mLeftArrayIndex;
  const XrRect2Di eyeRect = useRight ? request.mRightRect : request.mLeftRect;

  outSourceWidth =
    (leftInfo.mWidth > 0u) ? leftInfo.mWidth : request.mTargetWidth;
  outSourceHeight =
    (leftInfo.mHeight > 0u) ? leftInfo.mHeight : request.mTargetHeight;

  const auto storeQuadCache = [&](const QuadReadbackEntry& qe, const uint8_t* ptr) {
    if (!ptr || qe.mCacheKey == 0u || qe.mWidth == 0u || qe.mHeight == 0u || qe.mRowPitch == 0u) {
      return;
    }
    const size_t totalBytes =
      static_cast<size_t>(qe.mRowPitch) * static_cast<size_t>(qe.mHeight);
    if (totalBytes == 0u || totalBytes > (64u * 1024u * 1024u)) {
      return;
    }
#ifdef VDXROVR_32BIT_BUILD
    constexpr size_t kMaxVkCachedQuads = 6u;
#else
    constexpr size_t kMaxVkCachedQuads = 16u;
#endif
    if (mQuadCpuCache.size() >= kMaxVkCachedQuads && !mQuadCpuCache.contains(qe.mCacheKey)) {
      auto oldestIt = mQuadCpuCache.begin();
      for (auto it = mQuadCpuCache.begin(); it != mQuadCpuCache.end(); ++it) {
        if (it->second.mLastUsedMs < oldestIt->second.mLastUsedMs) {
          oldestIt = it;
        }
      }
      if (oldestIt != mQuadCpuCache.end()) {
        mQuadCpuCache.erase(oldestIt);
      }
    }
    auto& dst = mQuadCpuCache[qe.mCacheKey];
    dst.mSwapchainKey = qe.mSwapchainKey;
    dst.mGeneration = qe.mReleaseGeneration;
    dst.mLastUsedMs = nowMs;
    dst.mWidth = qe.mWidth;
    dst.mHeight = qe.mHeight;
    dst.mRowPitch = qe.mRowPitch;
    dst.mPixelFormat = qe.mPixelFormat;
    dst.mData.resize(totalBytes);
    std::memcpy(dst.mData.data(), ptr, totalBytes);
    dst.mOpaqueBounds = OpenXRMirror::ComputeOpaqueContentBounds(
      dst.mData.data(),
      dst.mWidth,
      dst.mHeight,
      dst.mRowPitch,
      dst.mPixelFormat,
      OpenXRMirror::LayerBlendMode::Premultiplied);
  };

  // Step 1: Drain completed slots in FIFO order. Update CPU caches from every
  // completed slot, but ONLY blend/rasterize the NEWEST completed slot once so
  // we never burn render-thread CPU on frames immediately overwritten.
  bool producedFrame = false;
  std::array<uint32_t, 3> readySlots {};
  uint32_t readyCount = 0u;
  for (uint32_t step = 0u; step < mMirrorSlots.size(); ++step) {
    const uint32_t idx =
      (mMirrorSlotHead + step) % static_cast<uint32_t>(mMirrorSlots.size());
    const auto& slot = mMirrorSlots[idx];
    if (!slot.mPending) {
      break;
    }
    if (!slot.mFence || mVK->GetFenceStatus(mDevice, slot.mFence.get()) != VK_SUCCESS) {
      break;
    }
    readySlots[readyCount++] = idx;
  }
  if (readyCount == 0u && mMirrorSlots[mMirrorSlotHead].mPending) {
    mMirrorBusyUntilMs = nowMs + 500u;
  }

  for (uint32_t ri = 0u; ri < readyCount; ++ri) {
    auto& readSlot = mMirrorSlots[readySlots[ri]];
    const bool isNewest = (ri + 1u == readyCount);
    const size_t outPixels =
      static_cast<size_t>(readSlot.mWidth) * static_cast<size_t>(readSlot.mHeight);

    // Map fresh quad buffers once: always persist into mQuadCpuCache, and keep
    // pointers alive if this is the newest slot for direct compositing.
    std::array<const uint8_t*, OpenXRMirror::kMaxQuadTextures> mappedQuads {};
    std::array<OpenXRMirror::OpaqueContentBounds, OpenXRMirror::kMaxQuadTextures> mappedQuadBounds {};
    std::array<bool, OpenXRMirror::kMaxQuadTextures> mappedQuadHasBounds {};
    for (uint32_t ti = 0u; ti < readSlot.mQuadTextureCount; ++ti) {
      auto& qe = readSlot.mQuadTextures[ti];
      if (!qe.mValid || !qe.mMemory || qe.mWidth == 0u || qe.mHeight == 0u) {
        continue;
      }
      if (!isNewest && qe.mCacheKey == 0u) {
        continue;
      }
      const VkDeviceSize qBytes =
        static_cast<VkDeviceSize>(qe.mRowPitch) * static_cast<VkDeviceSize>(qe.mHeight);
      void* ptr = nullptr;
      if (
        mVK->MapMemory(mDevice, qe.mMemory.get(), 0u, qBytes, 0u, &ptr) == VK_SUCCESS
        && ptr) {
        VkMappedMemoryRange invQ {
          .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
          .memory = qe.mMemory.get(),
          .offset = 0u,
          .size = VK_WHOLE_SIZE,
        };
        mVK->InvalidateMappedMemoryRanges(mDevice, 1u, &invQ);
        const auto* bytesPtr = static_cast<const uint8_t*>(ptr);
        if (qe.mCacheKey != 0u) {
          storeQuadCache(qe, bytesPtr);
        }
        if (isNewest) {
          mappedQuads[ti] = bytesPtr;
          if (qe.mCacheKey != 0u) {
            if (auto cit = mQuadCpuCache.find(qe.mCacheKey); cit != mQuadCpuCache.end()) {
              mappedQuadBounds[ti] = cit->second.mOpaqueBounds;
              mappedQuadHasBounds[ti] = true;
            }
          } else {
            mappedQuadBounds[ti] = OpenXRMirror::ComputeOpaqueContentBounds(
              bytesPtr,
              qe.mWidth,
              qe.mHeight,
              qe.mRowPitch,
              qe.mPixelFormat,
              OpenXRMirror::LayerBlendMode::Premultiplied);
            mappedQuadHasBounds[ti] = true;
          }
        } else {
          mVK->UnmapMemory(mDevice, qe.mMemory.get());
        }
      }
    }

    // Update mOvlProjCpuCache if this slot captured a fresh overlay projection.
    if (readSlot.mOvlProjValid && readSlot.mOvlProjReadbackMemory && outPixels > 0u) {
      const VkDeviceSize ovlProjBytes = static_cast<VkDeviceSize>(outPixels) * 4u;
      void* mappedOp = nullptr;
      if (
        mVK->MapMemory(
          mDevice, readSlot.mOvlProjReadbackMemory.get(), 0u, ovlProjBytes, 0u, &mappedOp)
          == VK_SUCCESS
        && mappedOp) {
        VkMappedMemoryRange invOp {
          .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
          .memory = readSlot.mOvlProjReadbackMemory.get(),
          .offset = 0u,
          .size = VK_WHOLE_SIZE,
        };
        mVK->InvalidateMappedMemoryRanges(mDevice, 1u, &invOp);
        mOvlProjCpuCache.mSwapchainKey = readSlot.mOvlProjSwapchainKey;
        mOvlProjCpuCache.mGeneration = readSlot.mOvlProjGeneration;
        mOvlProjCpuCache.mWidth = readSlot.mWidth;
        mOvlProjCpuCache.mHeight = readSlot.mHeight;
        mOvlProjCpuCache.mValidX0 = readSlot.mOvlProjValidX0;
        mOvlProjCpuCache.mValidY0 = readSlot.mOvlProjValidY0;
        mOvlProjCpuCache.mValidX1 = readSlot.mOvlProjValidX1;
        mOvlProjCpuCache.mValidY1 = readSlot.mOvlProjValidY1;
        mOvlProjCpuCache.mData.resize(static_cast<size_t>(ovlProjBytes));
        std::memcpy(
          mOvlProjCpuCache.mData.data(), mappedOp, static_cast<size_t>(ovlProjBytes));
        mOvlProjCpuCache.mValid = true;
        mVK->UnmapMemory(mDevice, readSlot.mOvlProjReadbackMemory.get());
      }
    }

    if (isNewest && outPixels > 0u) {
      bool readyBase = false;
      if (readSlot.mHasProjection && readSlot.mReadbackMemory) {
        const VkDeviceSize byteCount = static_cast<VkDeviceSize>(outPixels) * 4u;
        void* mapped = nullptr;
        if (
          mVK->MapMemory(
            mDevice, readSlot.mReadbackMemory.get(), 0u, byteCount, 0u, &mapped)
            == VK_SUCCESS
          && mapped) {
          VkMappedMemoryRange invRange {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = readSlot.mReadbackMemory.get(),
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
          };
          mVK->InvalidateMappedMemoryRanges(mDevice, 1u, &invRange);
          outBgra.resize(static_cast<size_t>(byteCount));
          bool mergedBlended = false;
          if (readSlot.mBlendedFrame && readSlot.mReadbackMemoryRight) {
            void* mappedRight = nullptr;
            if (
              mVK->MapMemory(
                mDevice,
                readSlot.mReadbackMemoryRight.get(),
                0u,
                byteCount,
                0u,
                &mappedRight)
                == VK_SUCCESS
              && mappedRight) {
              VkMappedMemoryRange invRight {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = readSlot.mReadbackMemoryRight.get(),
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
              };
              mVK->InvalidateMappedMemoryRanges(mDevice, 1u, &invRight);
              const auto* srcL = static_cast<const uint8_t*>(mapped);
              const auto* srcR = static_cast<const uint8_t*>(mappedRight);
              const auto& lay = readSlot.mBlendLayout;
              const int32_t w = static_cast<int32_t>(readSlot.mWidth);
              const int32_t h = static_cast<int32_t>(readSlot.mHeight);
              const int32_t f0 = std::clamp(lay.mFeatherX0, 0, w);
              const int32_t f1 = std::clamp(lay.mFeatherX1, f0, w);
              const int32_t fSpan = f1 - f0;
              const float invFW = (fSpan > 0) ? (1.0f / static_cast<float>(fSpan)) : 0.0f;
              std::array<uint16_t, 128> featherLut {};
              const int32_t lutCount = (std::min)(fSpan, static_cast<int32_t>(featherLut.size()));
              for (int32_t fi = 0; fi < lutCount; ++fi) {
                const float t = (static_cast<float>(fi) + 0.5f) * invFW;
                featherLut[static_cast<size_t>(fi)] = static_cast<uint16_t>(
                  (OpenXRMirror::Smoothstep01(t) * 256.0f) + 0.5f);
              }
              const int32_t lx0 = std::clamp(lay.mLeftDst.mDstX0, 0, w);
              const int32_t lx1 = std::clamp(lay.mLeftDst.mDstX1, lx0, w);
              const int32_t rx0 = std::clamp(lay.mRightDst.mDstX0, 0, w);
              const int32_t rx1 = std::clamp(lay.mRightDst.mDstX1, rx0, w);
              const bool fullRowOverlap = (lx0 == 0 && rx1 == w && lx1 >= f1 && rx0 <= f0);
              for (int32_t y = 0; y < h; ++y) {
                const bool inLY =
                  (y >= lay.mLeftDst.mDstY0 && y < lay.mLeftDst.mDstY1);
                const bool inRY =
                  (y >= lay.mRightDst.mDstY0 && y < lay.mRightDst.mDstY1);
                const uint8_t* rowL = srcL + static_cast<size_t>(y) * w * 4u;
                const uint8_t* rowR = srcR + static_cast<size_t>(y) * w * 4u;
                uint8_t* rowOut = outBgra.data() + static_cast<size_t>(y) * w * 4u;
                if (fullRowOverlap && inLY && inRY) {
                  if (f0 > 0) {
                    std::memcpy(rowOut, rowL, static_cast<size_t>(f0) * 4u);
                  }
                  for (int32_t x = f0; x < f1; ++x) {
                    const size_t px = static_cast<size_t>(x) * 4u;
                    const int32_t fi = x - f0;
                    const uint32_t wR = (fi < lutCount)
                      ? static_cast<uint32_t>(featherLut[static_cast<size_t>(fi)])
                      : static_cast<uint32_t>(
                          (OpenXRMirror::Smoothstep01((static_cast<float>(fi) + 0.5f) * invFW) * 256.0f) + 0.5f);
                    const uint32_t wL = 256u - wR;
                    rowOut[px + 0] = static_cast<uint8_t>((rowL[px + 0] * wL + rowR[px + 0] * wR + 128u) >> 8);
                    rowOut[px + 1] = static_cast<uint8_t>((rowL[px + 1] * wL + rowR[px + 1] * wR + 128u) >> 8);
                    rowOut[px + 2] = static_cast<uint8_t>((rowL[px + 2] * wL + rowR[px + 2] * wR + 128u) >> 8);
                    rowOut[px + 3] = 255u;
                  }
                  if (f1 < w) {
                    std::memcpy(
                      rowOut + static_cast<size_t>(f1) * 4u,
                      rowR + static_cast<size_t>(f1) * 4u,
                      static_cast<size_t>(w - f1) * 4u);
                  }
                  continue;
                }
                for (int32_t x = 0; x < w; ++x) {
                  const bool hasL = inLY && (x >= lx0 && x < lx1);
                  const bool hasR = inRY && (x >= rx0 && x < rx1);
                  const size_t px = static_cast<size_t>(x) * 4u;
                  if (hasL && !hasR) {
                    std::memcpy(rowOut + px, rowL + px, 4u);
                    rowOut[px + 3] = 255u;
                  } else if (!hasL && hasR) {
                    std::memcpy(rowOut + px, rowR + px, 4u);
                    rowOut[px + 3] = 255u;
                  } else if (hasL && hasR) {
                    if (x < f0 || (f1 <= f0 && !lay.mRightDominant)) {
                      std::memcpy(rowOut + px, rowL + px, 4u);
                      rowOut[px + 3] = 255u;
                    } else if (x >= f1) {
                      std::memcpy(rowOut + px, rowR + px, 4u);
                      rowOut[px + 3] = 255u;
                    } else {
                      const int32_t fi = x - f0;
                      const uint32_t wR = (fi < lutCount)
                        ? static_cast<uint32_t>(featherLut[static_cast<size_t>(fi)])
                        : static_cast<uint32_t>(
                            (OpenXRMirror::Smoothstep01((static_cast<float>(fi) + 0.5f) * invFW) * 256.0f) + 0.5f);
                      const uint32_t wL = 256u - wR;
                      rowOut[px + 0] = static_cast<uint8_t>((rowL[px + 0] * wL + rowR[px + 0] * wR + 128u) >> 8);
                      rowOut[px + 1] = static_cast<uint8_t>((rowL[px + 1] * wL + rowR[px + 1] * wR + 128u) >> 8);
                      rowOut[px + 2] = static_cast<uint8_t>((rowL[px + 2] * wL + rowR[px + 2] * wR + 128u) >> 8);
                      rowOut[px + 3] = 255u;
                    }
                  } else {
                    rowOut[px + 0] = 20u;
                    rowOut[px + 1] = 13u;
                    rowOut[px + 2] = 10u;
                    rowOut[px + 3] = 255u;
                  }
                }
              }
              mVK->UnmapMemory(mDevice, readSlot.mReadbackMemoryRight.get());
              mergedBlended = true;
            }
          }
          if (!mergedBlended) {
            std::memcpy(outBgra.data(), mapped, static_cast<size_t>(byteCount));
            for (size_t i = 3u; i < static_cast<size_t>(byteCount); i += 4u) {
              outBgra[i] = 255u;
            }
          }
          mVK->UnmapMemory(mDevice, readSlot.mReadbackMemory.get());

          // Save clean main projection base BEFORE overlays so paused/UI-only
          // frames never flash black.
          mLastProjBgra = outBgra;
          mLastProjWidth = readSlot.mWidth;
          mLastProjHeight = readSlot.mHeight;
          mLastProjTimestampMs = nowMs;
          readyBase = true;
        }
      } else {
        const bool canHoldLastProj =
          !mLastProjBgra.empty() && mLastProjWidth == readSlot.mWidth
          && mLastProjHeight == readSlot.mHeight
          && mLastProjBgra.size() == (outPixels * 4u)
          && (readSlot.mRequestHadProjection
              || (nowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs);
        if (canHoldLastProj) {
          outBgra = mLastProjBgra;
          readyBase = true;
        } else if (
          readSlot.mOverlayQuadCount > 0u || readSlot.mOvlProjValid
          || readSlot.mOvlProjUseCached) {
          outBgra.resize(outPixels * 4u);
          for (size_t i = 0u; i < outPixels; ++i) {
            outBgra[i * 4u + 0u] = 20u;
            outBgra[i * 4u + 1u] = 13u;
            outBgra[i * 4u + 2u] = 10u;
            outBgra[i * 4u + 3u] = 255u;
          }
          readyBase = true;
        }
      }

      if (readyBase) {
        if (
          (readSlot.mOvlProjValid || readSlot.mOvlProjUseCached)
          && mOvlProjCpuCache.mValid && mOvlProjCpuCache.mWidth == readSlot.mWidth
          && mOvlProjCpuCache.mHeight == readSlot.mHeight
          && mOvlProjCpuCache.mData.size() >= (outPixels * 4u)) {
          OpenXRMirror::BlendOverlayImageBgra(
            outBgra.data(),
            mOvlProjCpuCache.mData.data(),
            readSlot.mWidth,
            readSlot.mHeight,
            readSlot.mOvlProjBlendMode,
            mOvlProjCpuCache.mValidX0,
            mOvlProjCpuCache.mValidY0,
            mOvlProjCpuCache.mValidX1,
            mOvlProjCpuCache.mValidY1);
        }

        if (readSlot.mOverlayQuadCount > 0u) {
          std::array<OpenXRMirror::MirrorViewCamera, 2> cameras {};
          const uint32_t camCount = OpenXRMirror::ComputeMirrorViewCameras(
            readSlot.mEyeMode,
            readSlot.mLeftPose,
            readSlot.mLeftFov,
            readSlot.mLeftRect,
            readSlot.mLeftTexW,
            readSlot.mLeftTexH,
            readSlot.mRightPose,
            readSlot.mRightFov,
            readSlot.mRightRect,
            readSlot.mRightTexW,
            readSlot.mRightTexH,
            readSlot.mHasRightEye,
            readSlot.mWidth,
            readSlot.mHeight,
            cameras);

          for (uint32_t qi = 0u; qi < readSlot.mOverlayQuadCount; ++qi) {
            const auto& quad = readSlot.mOverlayQuads[qi];
            if (
              quad.mTextureIndex < readSlot.mQuadTextureCount
              && mappedQuads[quad.mTextureIndex]) {
              const auto& qe = readSlot.mQuadTextures[quad.mTextureIndex];
              const OpenXRMirror::OpaqueContentBounds* boundsPtr =
                mappedQuadHasBounds[quad.mTextureIndex]
                  ? &mappedQuadBounds[quad.mTextureIndex]
                  : nullptr;
              if (
                !boundsPtr || boundsPtr->mHasContent
                || quad.mBlendMode == OpenXRMirror::LayerBlendMode::Opaque) {
                OpenXRMirror::CompositeOverlayQuadBgra(
                  outBgra.data(),
                  readSlot.mWidth,
                  readSlot.mHeight,
                  mappedQuads[quad.mTextureIndex],
                  qe.mWidth,
                  qe.mHeight,
                  qe.mRowPitch,
                  qe.mPixelFormat,
                  std::span<const OpenXRMirror::MirrorViewCamera>(cameras.data(), camCount),
                  quad,
                  boundsPtr);
              }
            } else if (!quad.mIsOwnOverlay && static_cast<bool>(quad.mSwapchain)) {
              const uint64_t cKey = MakeVkQuadCacheKey(
                VRMirrorHandleToUInt64(quad.mSwapchain), quad.mArrayIndex);
              if (auto cit = mQuadCpuCache.find(cKey);
                  cit != mQuadCpuCache.end() && !cit->second.mData.empty()) {
                cit->second.mLastUsedMs = nowMs;
                if (
                  cit->second.mOpaqueBounds.mHasContent
                  || quad.mBlendMode == OpenXRMirror::LayerBlendMode::Opaque) {
                  OpenXRMirror::CompositeOverlayQuadBgra(
                    outBgra.data(),
                    readSlot.mWidth,
                    readSlot.mHeight,
                    cit->second.mData.data(),
                    cit->second.mWidth,
                    cit->second.mHeight,
                    cit->second.mRowPitch,
                    cit->second.mPixelFormat,
                    std::span<const OpenXRMirror::MirrorViewCamera>(cameras.data(), camCount),
                    quad,
                    &cit->second.mOpaqueBounds);
                }
              }
            }
          }
        }
        outWidth = readSlot.mWidth;
        outHeight = readSlot.mHeight;
        producedFrame = true;
      }

      for (uint32_t ti = 0u; ti < readSlot.mQuadTextureCount; ++ti) {
        if (mappedQuads[ti] && readSlot.mQuadTextures[ti].mMemory) {
          mVK->UnmapMemory(mDevice, readSlot.mQuadTextures[ti].mMemory.get());
        }
      }
    }

    readSlot.mPending = false;
  }
  if (readyCount > 0u) {
    mMirrorSlotHead =
      (mMirrorSlotHead + readyCount) % static_cast<uint32_t>(mMirrorSlots.size());
  }

  // Evaluate secondary projection freshness
  const bool ovlLeftFresh =
    request.mHasOverlayProjection && ovlProjLeftInfo.mIsFreshThisEpoch
    && static_cast<bool>(ovlProjLeftInfo.mImage) && ovlProjLeftInfo.mSamples <= 1u
    && ovlProjLeftInfo.mWidth > 0u && ovlProjLeftInfo.mHeight > 0u
    && request.mOvlProjLeftArrayIndex < ovlProjLeftInfo.mArraySize;
  const bool ovlRightFresh =
    request.mHasOverlayProjection && ovlProjRightInfo.mIsFreshThisEpoch
    && static_cast<bool>(ovlProjRightInfo.mImage) && ovlProjRightInfo.mSamples <= 1u
    && ovlProjRightInfo.mWidth > 0u && ovlProjRightInfo.mHeight > 0u
    && request.mOvlProjRightArrayIndex < ovlProjRightInfo.mArraySize;
  if (!ovlRightFresh && ovlLeftFresh) {
    ovlProjRightInfo = ovlProjLeftInfo;
  }
  const bool ovlProjUseRight =
    (request.mEyeMode == VRMirrorEyeMode::Right)
    || (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
  const AppImgInfo& ovlProjActive =
    ovlProjUseRight ? ovlProjRightInfo : ovlProjLeftInfo;
  const bool ovlProjFreshAny = ovlProjUseRight ? (ovlRightFresh || ovlLeftFresh) : ovlLeftFresh;
  if (
    ovlProjFreshAny
    && (!mOvlProjCpuCache.mValid
        || mOvlProjCpuCache.mSwapchainKey != ovlProjActive.mSwapchainKey)) {
    hasUncachedFreshUi = true;
  }

  const bool needGpuWork = hasProjImg || ovlProjFreshAny || (quadSourceCount > 0u);
  if (!needGpuWork) {
    // Pure-CPU composite path when world & UI textures are paused/static on GPU
    // (e.g., modal menu open) so head rotation still updates 3D UI smoothly with
    // zero Vulkan barriers on VDXR-owned swapchains.
    const bool anyPendingSlot = mMirrorSlots[mMirrorSlotHead].mPending;
    const uint64_t cpuMinIntervalMs =
      (nowMs < mMirrorBusyUntilMs) ? 33u : 16u;
    const bool dueForFrame =
      (mLastMirrorSubmitMs == 0u) || ((nowMs - mLastMirrorSubmitMs) >= cpuMinIntervalMs);
    if (!producedFrame && !anyPendingSlot && dueForFrame) {
      const size_t outPixels =
        static_cast<size_t>(request.mTargetWidth) * static_cast<size_t>(request.mTargetHeight);
      if (outPixels > 0u) {
        const bool canHoldLastProj =
          !mLastProjBgra.empty() && mLastProjWidth == request.mTargetWidth
          && mLastProjHeight == request.mTargetHeight
          && mLastProjBgra.size() == (outPixels * 4u)
          && (request.mHasProjection
              || (nowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs);
        bool readyBase = false;
        if (canHoldLastProj) {
          outBgra = mLastProjBgra;
          readyBase = true;
        } else if (hasAnyCachedQuad || (request.mHasOverlayProjection && mOvlProjCpuCache.mValid)) {
          outBgra.resize(outPixels * 4u);
          for (size_t i = 0u; i < outPixels; ++i) {
            outBgra[i * 4u + 0u] = 20u;
            outBgra[i * 4u + 1u] = 13u;
            outBgra[i * 4u + 2u] = 10u;
            outBgra[i * 4u + 3u] = 255u;
          }
          readyBase = true;
        }
        if (readyBase) {
          if (
            request.mHasOverlayProjection && mOvlProjCpuCache.mValid
            && mOvlProjCpuCache.mWidth == request.mTargetWidth
            && mOvlProjCpuCache.mHeight == request.mTargetHeight
            && mOvlProjCpuCache.mData.size() >= (outPixels * 4u)) {
            OpenXRMirror::BlendOverlayImageBgra(
              outBgra.data(),
              mOvlProjCpuCache.mData.data(),
              request.mTargetWidth,
              request.mTargetHeight,
              request.mOvlProjBlendMode,
              mOvlProjCpuCache.mValidX0,
              mOvlProjCpuCache.mValidY0,
              mOvlProjCpuCache.mValidX1,
              mOvlProjCpuCache.mValidY1);
          }
          if (quadCount > 0u) {
            std::array<OpenXRMirror::MirrorViewCamera, 2> cameras {};
            const uint32_t camCount = OpenXRMirror::ComputeMirrorViewCameras(
              request.mEyeMode,
              request.mLeftPose,
              request.mLeftFov,
              request.mLeftRect,
              (leftInfo.mWidth > 0u) ? leftInfo.mWidth : request.mTargetWidth,
              (leftInfo.mHeight > 0u) ? leftInfo.mHeight : request.mTargetHeight,
              request.mRightPose,
              request.mRightFov,
              request.mRightRect,
              (rightInfo.mWidth > 0u) ? rightInfo.mWidth : request.mTargetWidth,
              (rightInfo.mHeight > 0u) ? rightInfo.mHeight : request.mTargetHeight,
              request.mHasRightEye,
              request.mTargetWidth,
              request.mTargetHeight,
              cameras);
            for (uint32_t qi = 0u; qi < quadCount; ++qi) {
              const auto& quad = resolvedQuads[qi];
              if (quad.mIsOwnOverlay || !static_cast<bool>(quad.mSwapchain)) {
                continue;
              }
              const uint64_t cKey = MakeVkQuadCacheKey(
                VRMirrorHandleToUInt64(quad.mSwapchain), quad.mArrayIndex);
              if (auto cit = mQuadCpuCache.find(cKey);
                  cit != mQuadCpuCache.end() && !cit->second.mData.empty()) {
                cit->second.mLastUsedMs = nowMs;
                if (
                  cit->second.mOpaqueBounds.mHasContent
                  || quad.mBlendMode == OpenXRMirror::LayerBlendMode::Opaque) {
                  OpenXRMirror::CompositeOverlayQuadBgra(
                    outBgra.data(),
                    request.mTargetWidth,
                    request.mTargetHeight,
                    cit->second.mData.data(),
                    cit->second.mWidth,
                    cit->second.mHeight,
                    cit->second.mRowPitch,
                    cit->second.mPixelFormat,
                    std::span<const OpenXRMirror::MirrorViewCamera>(cameras.data(), camCount),
                    quad,
                    &cit->second.mOpaqueBounds);
                }
              }
            }
          }
          outWidth = request.mTargetWidth;
          outHeight = request.mTargetHeight;
          mLastMirrorSubmitMs = nowMs;
          producedFrame = true;
        }
      }
    }
    return producedFrame;
  }

  // Step 2: Submit a new blit/readback into a free slot at <= 60 Hz (bypassing
  // throttle once when an uncached fresh UI swapchain is released so one-shot
  // static UI layers are captured on their exact release epoch).
  const uint64_t mirrorMinIntervalMs =
    (nowMs < mMirrorBusyUntilMs) ? 33u : 16u;
  if (
    !hasUncachedFreshUi && mLastMirrorSubmitMs != 0u
    && (nowMs - mLastMirrorSubmitMs) < mirrorMinIntervalMs) {
    return producedFrame;
  }

  uint32_t freeIdx = static_cast<uint32_t>(mMirrorSlots.size());
  for (uint32_t offset = 0u; offset < mMirrorSlots.size(); ++offset) {
    const uint32_t candidate =
      (mMirrorSlotHead + offset) % static_cast<uint32_t>(mMirrorSlots.size());
    if (!mMirrorSlots[candidate].mPending) {
      freeIdx = candidate;
      break;
    }
  }
  if (freeIdx >= mMirrorSlots.size()) {
    mMirrorBusyUntilMs = nowMs + 500u;
    return producedFrame;
  }

  auto& writeSlot = mMirrorSlots[freeIdx];
  if (this->EnsureMirrorSlot(writeSlot, request.mTargetWidth, request.mTargetHeight)) {
    const auto computeCrop = [](const XrRect2Di& rect,
                                const uint32_t imgW,
                                const uint32_t imgH,
                                const float desiredAspect,
                                int32_t& outX,
                                int32_t& outY,
                                int32_t& outW,
                                int32_t& outH) {
      const int32_t rx = std::clamp(rect.offset.x, 0, static_cast<int32_t>(imgW));
      const int32_t ry = std::clamp(rect.offset.y, 0, static_cast<int32_t>(imgH));
      const int32_t rw = (rect.extent.width > 0)
        ? std::clamp(rect.extent.width, 1, static_cast<int32_t>(imgW) - rx)
        : (std::max)(1, static_cast<int32_t>(imgW) - rx);
      const int32_t rh = (rect.extent.height > 0)
        ? std::clamp(rect.extent.height, 1, static_cast<int32_t>(imgH) - ry)
        : (std::max)(1, static_cast<int32_t>(imgH) - ry);
      const float srcAspect = static_cast<float>(rw) / static_cast<float>(rh);
      outX = rx;
      outY = ry;
      outW = rw;
      outH = rh;
      if (srcAspect > desiredAspect) {
        outW = (std::max)(1, static_cast<int32_t>(std::lround(rh * desiredAspect)));
        outX = rx + ((rw - outW) / 2);
      } else if (srcAspect < desiredAspect) {
        outH = (std::max)(1, static_cast<int32_t>(std::lround(rw / desiredAspect)));
        outY = ry + ((rh - outH) / 2);
      }
    };

    VkCommandBuffer cb = writeSlot.mCmdBuffer;
    mVK->ResetCommandBuffer(cb, 0u);
    VkCommandBufferBeginInfo beginInfo {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (mVK->BeginCommandBuffer(cb, &beginInfo) == VK_SUCCESS) {
      const bool distinctRightSubresource = isBoth
        && (VRMirrorHandleToUInt64(rightInfo.mImage)
              != VRMirrorHandleToUInt64(leftInfo.mImage)
            || request.mRightArrayIndex != request.mLeftArrayIndex);

      OpenXRMirror::BlendLayout blendLayout {};
      bool blendedSingleEye = false;
      if (isBlended) {
        const bool rightDom =
          (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
        blendLayout = OpenXRMirror::ComputeBlendLayout(
          request.mLeftFov,
          request.mRightFov,
          request.mLeftOrientation,
          request.mRightOrientation,
          request.mTargetWidth,
          request.mTargetHeight,
          rightDom);
        const bool needSecondary = rightDom
          ? (blendLayout.mFeatherX1 > 0)
          : (blendLayout.mFeatherX0 < static_cast<int32_t>(request.mTargetWidth));
        blendedSingleEye = !needSecondary;
      }
      const bool useBlendedRightSlot = isBlended && !blendedSingleEye
        && this->EnsureMirrorSlotRight(
          writeSlot, request.mTargetWidth, request.mTargetHeight);

      const uint32_t ovlProjSlice = ovlProjUseRight
        ? request.mOvlProjRightArrayIndex
        : request.mOvlProjLeftArrayIndex;
      const XrRect2Di ovlProjRect = ovlProjUseRight
        ? request.mOvlProjRightRect
        : request.mOvlProjLeftRect;
      const bool copyOvlProj = ovlProjFreshAny
        && this->EnsureMirrorSlotOvlProj(
          writeSlot, request.mTargetWidth, request.mTargetHeight);
      const bool ovlProjSbs =
        copyOvlProj && (request.mEyeMode == VRMirrorEyeMode::Both) && ovlLeftFresh;

      for (uint32_t ti = 0u; ti < OpenXRMirror::kMaxQuadTextures; ++ti) {
        writeSlot.mQuadTextures[ti].mValid = false;
        writeSlot.mQuadTextures[ti].mCacheKey = 0u;
      }
      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        const auto& qs = quadSources[ti];
        const uint64_t qRowPitch =
          static_cast<uint64_t>(qs.mWidth) * static_cast<uint64_t>(qs.mBytesPerPixel);
        const uint64_t qBytes = qRowPitch * static_cast<uint64_t>(qs.mHeight);
        auto& qe = writeSlot.mQuadTextures[ti];
        if (this->EnsureMirrorSlotQuadBuffer(qe, qBytes)) {
          qe.mCacheKey = qs.mCacheKey;
          qe.mSwapchainKey = qs.mSwapchainKey;
          qe.mReleaseGeneration = qs.mReleaseGeneration;
          qe.mWidth = qs.mWidth;
          qe.mHeight = qs.mHeight;
          qe.mRowPitch = static_cast<uint32_t>(qRowPitch);
          qe.mPixelFormat = qs.mPixelFormat;
          qe.mValid = true;
        }
      }

      struct TrackedSrcBarrier {
        VkImage mImage {VK_NULL_HANDLE};
        uint32_t mLayer {0};
        VkImageLayout mRestoreLayout {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      };
      std::array<TrackedSrcBarrier, 6 + OpenXRMirror::kMaxQuadTextures> srcBarriers {};
      uint32_t srcBarrierCount = 0u;
      const auto addSrcBarrier = [&](const VkImage img,
                                     const uint32_t layer,
                                     const VkImageLayout expectedLayout) {
        const uint64_t key = VRMirrorHandleToUInt64(img);
        for (uint32_t bi = 0u; bi < srcBarrierCount; ++bi) {
          if (
            VRMirrorHandleToUInt64(srcBarriers[bi].mImage) == key
            && srcBarriers[bi].mLayer == layer) {
            return;
          }
        }
        if (srcBarrierCount < srcBarriers.size()) {
          srcBarriers[srcBarrierCount++] = {img, layer, expectedLayout};
        }
      };

      if (hasProjImg) {
        if (blendedSingleEye) {
          const bool rightDom =
            (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
          const auto& domInfo = rightDom ? rightInfo : leftInfo;
          const uint32_t domSlice =
            rightDom ? request.mRightArrayIndex : request.mLeftArrayIndex;
          addSrcBarrier(domInfo.mImage, domSlice, domInfo.mExpectedLayout);
        } else if (isBoth) {
          addSrcBarrier(leftInfo.mImage, request.mLeftArrayIndex, leftInfo.mExpectedLayout);
          if (distinctRightSubresource) {
            addSrcBarrier(
              rightInfo.mImage, request.mRightArrayIndex, rightInfo.mExpectedLayout);
          }
        } else {
          addSrcBarrier(primaryInfo.mImage, eyeSlice, primaryInfo.mExpectedLayout);
        }
      }
      if (copyOvlProj) {
        if (ovlProjSbs) {
          addSrcBarrier(
            ovlProjLeftInfo.mImage,
            request.mOvlProjLeftArrayIndex,
            ovlProjLeftInfo.mExpectedLayout);
          if (ovlRightFresh) {
            addSrcBarrier(
              ovlProjRightInfo.mImage,
              request.mOvlProjRightArrayIndex,
              ovlProjRightInfo.mExpectedLayout);
          }
        } else {
          addSrcBarrier(
            ovlProjActive.mImage, ovlProjSlice, ovlProjActive.mExpectedLayout);
        }
      }
      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (writeSlot.mQuadTextures[ti].mValid) {
          addSrcBarrier(
            quadSources[ti].mImage,
            quadSources[ti].mArrayLayer,
            quadSources[ti].mExpectedLayout);
        }
      }

      std::array<VkImageMemoryBarrier, 10 + OpenXRMirror::kMaxQuadTextures> preBarriers {};
      uint32_t preCount = 0u;
      for (uint32_t bi = 0u; bi < srcBarrierCount; ++bi) {
        auto& b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = srcBarriers[bi].mRestoreLayout;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = srcBarriers[bi].mImage;
        b.subresourceRange = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, srcBarriers[bi].mLayer, 1u};
      }
      if (hasProjImg) {
        auto& b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0u;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mBlitImage.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      if (useBlendedRightSlot) {
        auto& b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0u;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mBlitImageRight.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      if (copyOvlProj) {
        auto& b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0u;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mOvlProjBlitImage.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }

      if (preCount > 0u) {
        mVK->CmdPipelineBarrier(
          cb,
          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT,
          0u,
          0u,
          nullptr,
          0u,
          nullptr,
          preCount,
          preBarriers.data());
      }

      const auto blitClippedEye = [&](const VkImage srcImg,
                                      const uint32_t srcSlice,
                                      const XrRect2Di& srcSubRect,
                                      const uint32_t imgW,
                                      const uint32_t imgH,
                                      const OpenXRMirror::BlendEyeRect& dstEye,
                                      const VkImage dstImg,
                                      int32_t* outValidX0 = nullptr,
                                      int32_t* outValidY0 = nullptr,
                                      int32_t* outValidX1 = nullptr,
                                      int32_t* outValidY1 = nullptr) {
        const int32_t sx0 = std::clamp(srcSubRect.offset.x, 0, static_cast<int32_t>(imgW));
        const int32_t sy0 = std::clamp(srcSubRect.offset.y, 0, static_cast<int32_t>(imgH));
        const int32_t sw = (srcSubRect.extent.width > 0)
          ? std::clamp(srcSubRect.extent.width, 1, static_cast<int32_t>(imgW) - sx0)
          : (std::max)(1, static_cast<int32_t>(imgW) - sx0);
        const int32_t sh = (srcSubRect.extent.height > 0)
          ? std::clamp(srcSubRect.extent.height, 1, static_cast<int32_t>(imgH) - sy0)
          : (std::max)(1, static_cast<int32_t>(imgH) - sy0);

        const int32_t tgtW = static_cast<int32_t>(request.mTargetWidth);
        const int32_t tgtH = static_cast<int32_t>(request.mTargetHeight);
        const int32_t cdx0 = std::clamp(dstEye.mDstX0, 0, tgtW);
        const int32_t cdx1 = std::clamp(dstEye.mDstX1, 0, tgtW);
        const int32_t cdy0 = std::clamp(dstEye.mDstY0, 0, tgtH);
        const int32_t cdy1 = std::clamp(dstEye.mDstY1, 0, tgtH);
        if (cdx1 <= cdx0 || cdy1 <= cdy0) {
          return;
        }
        if (outValidX0) {
          *outValidX0 = cdx0;
          *outValidY0 = cdy0;
          *outValidX1 = cdx1;
          *outValidY1 = cdy1;
        }

        const float fullDstW = static_cast<float>((std::max)(1, dstEye.mDstX1 - dstEye.mDstX0));
        const float fullDstH = static_cast<float>((std::max)(1, dstEye.mDstY1 - dstEye.mDstY0));
        const float u0 = static_cast<float>(cdx0 - dstEye.mDstX0) / fullDstW;
        const float u1 = static_cast<float>(cdx1 - dstEye.mDstX0) / fullDstW;
        const float v0 = static_cast<float>(cdy0 - dstEye.mDstY0) / fullDstH;
        const float v1 = static_cast<float>(cdy1 - dstEye.mDstY0) / fullDstH;

        const int32_t csx0 = std::clamp(
          sx0 + static_cast<int32_t>(std::lround(u0 * static_cast<float>(sw))),
          0,
          static_cast<int32_t>(imgW) - 1);
        const int32_t csx1 = std::clamp(
          sx0 + static_cast<int32_t>(std::lround(u1 * static_cast<float>(sw))),
          csx0 + 1,
          static_cast<int32_t>(imgW));
        const int32_t csy0 = std::clamp(
          sy0 + static_cast<int32_t>(std::lround(v0 * static_cast<float>(sh))),
          0,
          static_cast<int32_t>(imgH) - 1);
        const int32_t csy1 = std::clamp(
          sy0 + static_cast<int32_t>(std::lround(v1 * static_cast<float>(sh))),
          csy0 + 1,
          static_cast<int32_t>(imgH));

        VkImageBlit blit {};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, srcSlice, 1u};
        blit.srcOffsets[0] = {csx0, csy0, 0};
        blit.srcOffsets[1] = {csx1, csy1, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        blit.dstOffsets[0] = {cdx0, cdy0, 0};
        blit.dstOffsets[1] = {cdx1, cdy1, 1};
        mVK->CmdBlitImage(
          cb,
          srcImg,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          dstImg,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          1u,
          &blit,
          VK_FILTER_LINEAR);
      };

      if (hasProjImg) {
        if (blendedSingleEye) {
          const bool rightDom =
            (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
          const auto& domInfo = rightDom ? rightInfo : leftInfo;
          blitClippedEye(
            domInfo.mImage,
            rightDom ? request.mRightArrayIndex : request.mLeftArrayIndex,
            rightDom ? request.mRightRect : request.mLeftRect,
            domInfo.mWidth,
            domInfo.mHeight,
            rightDom ? blendLayout.mRightDst : blendLayout.mLeftDst,
            writeSlot.mBlitImage.get());
        } else if (useBlendedRightSlot) {
          blitClippedEye(
            leftInfo.mImage,
            request.mLeftArrayIndex,
            request.mLeftRect,
            leftInfo.mWidth,
            leftInfo.mHeight,
            blendLayout.mLeftDst,
            writeSlot.mBlitImage.get());
          blitClippedEye(
            rightInfo.mImage,
            request.mRightArrayIndex,
            request.mRightRect,
            rightInfo.mWidth,
            rightInfo.mHeight,
            blendLayout.mRightDst,
            writeSlot.mBlitImageRight.get());
        } else if (isBoth) {
          const int32_t halfW = static_cast<int32_t>(request.mTargetWidth / 2u);
          const float halfAspect =
            static_cast<float>(halfW) / static_cast<float>(request.mTargetHeight);
          int32_t lx = 0, ly = 0, lw = 0, lh = 0;
          computeCrop(
            request.mLeftRect, leftInfo.mWidth, leftInfo.mHeight, halfAspect, lx, ly, lw, lh);
          VkImageBlit leftBlit {};
          leftBlit.srcSubresource = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0u, request.mLeftArrayIndex, 1u};
          leftBlit.srcOffsets[0] = {lx, ly, 0};
          leftBlit.srcOffsets[1] = {lx + lw, ly + lh, 1};
          leftBlit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          leftBlit.dstOffsets[0] = {0, 0, 0};
          leftBlit.dstOffsets[1] = {halfW, static_cast<int32_t>(request.mTargetHeight), 1};
          mVK->CmdBlitImage(
            cb,
            leftInfo.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &leftBlit,
            VK_FILTER_LINEAR);

          int32_t rx = 0, ry = 0, rw = 0, rh = 0;
          computeCrop(
            request.mRightRect, rightInfo.mWidth, rightInfo.mHeight, halfAspect, rx, ry, rw, rh);
          VkImageBlit rightBlit {};
          rightBlit.srcSubresource = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0u, request.mRightArrayIndex, 1u};
          rightBlit.srcOffsets[0] = {rx, ry, 0};
          rightBlit.srcOffsets[1] = {rx + rw, ry + rh, 1};
          rightBlit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          rightBlit.dstOffsets[0] = {halfW, 0, 0};
          rightBlit.dstOffsets[1] = {
            static_cast<int32_t>(request.mTargetWidth),
            static_cast<int32_t>(request.mTargetHeight),
            1};
          mVK->CmdBlitImage(
            cb,
            rightInfo.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &rightBlit,
            VK_FILTER_LINEAR);
        } else {
          const float targetAspect = static_cast<float>(request.mTargetWidth)
            / static_cast<float>(request.mTargetHeight);
          int32_t cropX = 0, cropY = 0, cropW = 0, cropH = 0;
          computeCrop(
            eyeRect, primaryInfo.mWidth, primaryInfo.mHeight, targetAspect, cropX, cropY, cropW, cropH);
          VkImageBlit blit {};
          blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, eyeSlice, 1u};
          blit.srcOffsets[0] = {cropX, cropY, 0};
          blit.srcOffsets[1] = {cropX + cropW, cropY + cropH, 1};
          blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          blit.dstOffsets[0] = {0, 0, 0};
          blit.dstOffsets[1] = {
            static_cast<int32_t>(request.mTargetWidth),
            static_cast<int32_t>(request.mTargetHeight),
            1};
          mVK->CmdBlitImage(
            cb,
            primaryInfo.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &blit,
            VK_FILTER_LINEAR);
        }
      }

      int32_t ovlValidX0 = 0;
      int32_t ovlValidY0 = 0;
      int32_t ovlValidX1 = static_cast<int32_t>(request.mTargetWidth);
      int32_t ovlValidY1 = static_cast<int32_t>(request.mTargetHeight);
      if (copyOvlProj) {
        if (mVK->CmdClearColorImage) {
          const VkClearColorValue clearZero {{0.0f, 0.0f, 0.0f, 0.0f}};
          const VkImageSubresourceRange clearRange {
            VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
          mVK->CmdClearColorImage(
            cb,
            writeSlot.mOvlProjBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            &clearZero,
            1u,
            &clearRange);
          // WAW barrier so CmdClearColorImage completes before CmdBlitImage writes.
          VkImageMemoryBarrier clearToBlit {};
          clearToBlit.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
          clearToBlit.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          clearToBlit.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          clearToBlit.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          clearToBlit.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
          clearToBlit.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          clearToBlit.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          clearToBlit.image = writeSlot.mOvlProjBlitImage.get();
          clearToBlit.subresourceRange = clearRange;
          mVK->CmdPipelineBarrier(
            cb,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u,
            0u,
            nullptr,
            0u,
            nullptr,
            1u,
            &clearToBlit);
        }
        if (IsVRMirrorBlendedEyeMode(request.mEyeMode)) {
          const bool rightDom =
            (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
          const auto opLayout = OpenXRMirror::ComputeBlendLayout(
            request.mOvlProjLeftFov,
            request.mOvlProjRightFov,
            request.mOvlProjLeftOrientation,
            request.mOvlProjRightOrientation,
            request.mTargetWidth,
            request.mTargetHeight,
            rightDom);
          ovlValidX0 = 0;
          ovlValidY0 = 0;
          ovlValidX1 = 0;
          ovlValidY1 = 0;
          blitClippedEye(
            ovlProjActive.mImage,
            ovlProjSlice,
            ovlProjRect,
            ovlProjActive.mWidth,
            ovlProjActive.mHeight,
            rightDom ? opLayout.mRightDst : opLayout.mLeftDst,
            writeSlot.mOvlProjBlitImage.get(),
            &ovlValidX0,
            &ovlValidY0,
            &ovlValidX1,
            &ovlValidY1);
        } else if (ovlProjSbs) {
          const int32_t halfW = static_cast<int32_t>(request.mTargetWidth / 2u);
          const float halfAspect =
            static_cast<float>(halfW) / static_cast<float>(request.mTargetHeight);
          int32_t olx = 0, oly = 0, olw = 0, olh = 0;
          computeCrop(
            request.mOvlProjLeftRect,
            ovlProjLeftInfo.mWidth,
            ovlProjLeftInfo.mHeight,
            halfAspect,
            olx,
            oly,
            olw,
            olh);
          VkImageBlit opLeft {};
          opLeft.srcSubresource = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0u, request.mOvlProjLeftArrayIndex, 1u};
          opLeft.srcOffsets[0] = {olx, oly, 0};
          opLeft.srcOffsets[1] = {olx + olw, oly + olh, 1};
          opLeft.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          opLeft.dstOffsets[0] = {0, 0, 0};
          opLeft.dstOffsets[1] = {halfW, static_cast<int32_t>(request.mTargetHeight), 1};
          mVK->CmdBlitImage(
            cb,
            ovlProjLeftInfo.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mOvlProjBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &opLeft,
            VK_FILTER_LINEAR);

          const AppImgInfo& opRInfo = ovlRightFresh ? ovlProjRightInfo : ovlProjLeftInfo;
          const uint32_t opRSlice = ovlRightFresh
            ? request.mOvlProjRightArrayIndex
            : request.mOvlProjLeftArrayIndex;
          const XrRect2Di opRRect =
            ovlRightFresh ? request.mOvlProjRightRect : request.mOvlProjLeftRect;
          int32_t orx = 0, ory = 0, orw = 0, orh = 0;
          computeCrop(
            opRRect, opRInfo.mWidth, opRInfo.mHeight, halfAspect, orx, ory, orw, orh);
          VkImageBlit opRight {};
          opRight.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, opRSlice, 1u};
          opRight.srcOffsets[0] = {orx, ory, 0};
          opRight.srcOffsets[1] = {orx + orw, ory + orh, 1};
          opRight.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          opRight.dstOffsets[0] = {halfW, 0, 0};
          opRight.dstOffsets[1] = {
            static_cast<int32_t>(request.mTargetWidth),
            static_cast<int32_t>(request.mTargetHeight),
            1};
          mVK->CmdBlitImage(
            cb,
            opRInfo.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mOvlProjBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &opRight,
            VK_FILTER_LINEAR);
        } else {
          const float targetAspect = static_cast<float>(request.mTargetWidth)
            / static_cast<float>(request.mTargetHeight);
          int32_t ox = 0, oy = 0, ow = 0, oh = 0;
          computeCrop(
            ovlProjRect, ovlProjActive.mWidth, ovlProjActive.mHeight, targetAspect, ox, oy, ow, oh);
          VkImageBlit opBlit {};
          opBlit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, ovlProjSlice, 1u};
          opBlit.srcOffsets[0] = {ox, oy, 0};
          opBlit.srcOffsets[1] = {ox + ow, oy + oh, 1};
          opBlit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
          opBlit.dstOffsets[0] = {0, 0, 0};
          opBlit.dstOffsets[1] = {
            static_cast<int32_t>(request.mTargetWidth),
            static_cast<int32_t>(request.mTargetHeight),
            1};
          mVK->CmdBlitImage(
            cb,
            ovlProjActive.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            writeSlot.mOvlProjBlitImage.get(),
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u,
            &opBlit,
            VK_FILTER_LINEAR);
        }
      }

      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (!writeSlot.mQuadTextures[ti].mValid) {
          continue;
        }
        VkBufferImageCopy qCopy {};
        qCopy.imageSubresource = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, quadSources[ti].mArrayLayer, 1u};
        qCopy.imageExtent = {quadSources[ti].mWidth, quadSources[ti].mHeight, 1u};
        mVK->CmdCopyImageToBuffer(
          cb,
          quadSources[ti].mImage,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          writeSlot.mQuadTextures[ti].mBuffer.get(),
          1u,
          &qCopy);
      }

      std::array<VkImageMemoryBarrier, 10 + OpenXRMirror::kMaxQuadTextures> midBarriers {};
      uint32_t midCount = 0u;
      for (uint32_t bi = 0u; bi < srcBarrierCount; ++bi) {
        auto& b = midBarriers[midCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = srcBarriers[bi].mRestoreLayout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = srcBarriers[bi].mImage;
        b.subresourceRange = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, srcBarriers[bi].mLayer, 1u};
      }
      if (hasProjImg) {
        auto& b = midBarriers[midCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mBlitImage.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      if (useBlendedRightSlot) {
        auto& b = midBarriers[midCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mBlitImageRight.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }
      if (copyOvlProj) {
        auto& b = midBarriers[midCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = writeSlot.mOvlProjBlitImage.get();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
      }

      if (midCount > 0u) {
        mVK->CmdPipelineBarrier(
          cb,
          VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          0u,
          0u,
          nullptr,
          0u,
          nullptr,
          midCount,
          midBarriers.data());
      }

      VkBufferImageCopy copyRegion {};
      copyRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
      copyRegion.imageExtent = {request.mTargetWidth, request.mTargetHeight, 1u};
      if (hasProjImg) {
        mVK->CmdCopyImageToBuffer(
          cb,
          writeSlot.mBlitImage.get(),
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          writeSlot.mReadbackBuffer.get(),
          1u,
          &copyRegion);
      }
      if (useBlendedRightSlot) {
        mVK->CmdCopyImageToBuffer(
          cb,
          writeSlot.mBlitImageRight.get(),
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          writeSlot.mReadbackBufferRight.get(),
          1u,
          &copyRegion);
      }
      if (copyOvlProj) {
        mVK->CmdCopyImageToBuffer(
          cb,
          writeSlot.mOvlProjBlitImage.get(),
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          writeSlot.mOvlProjReadbackBuffer.get(),
          1u,
          &copyRegion);
      }

      if (mVK->EndCommandBuffer(cb) == VK_SUCCESS) {
        const VkFence fence = writeSlot.mFence.get();
        mVK->ResetFences(mDevice, 1u, &fence);
        VkSubmitInfo submitInfo {
          .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
          .commandBufferCount = 1u,
          .pCommandBuffers = &cb,
        };
        if (mVK->QueueSubmit(mQueue, 1u, &submitInfo, fence) == VK_SUCCESS) {
          writeSlot.mHasProjection = hasProjImg;
          writeSlot.mRequestHadProjection = request.mHasProjection;
          writeSlot.mBlendLayout = blendLayout;
          writeSlot.mBlendedFrame = useBlendedRightSlot;
          writeSlot.mOvlProjValid = copyOvlProj;
          writeSlot.mOvlProjUseCached =
            request.mHasOverlayProjection && !copyOvlProj && mOvlProjCpuCache.mValid;
          writeSlot.mOvlProjSwapchainKey = copyOvlProj ? ovlProjActive.mSwapchainKey : 0u;
          writeSlot.mOvlProjGeneration = copyOvlProj ? ovlProjActive.mReleaseGeneration : 0u;
          writeSlot.mOvlProjValidX0 = ovlValidX0;
          writeSlot.mOvlProjValidY0 = ovlValidY0;
          writeSlot.mOvlProjValidX1 = ovlValidX1;
          writeSlot.mOvlProjValidY1 = ovlValidY1;
          writeSlot.mOvlProjBlendMode = request.mOvlProjBlendMode;
          writeSlot.mQuadTextureCount = quadSourceCount;
          writeSlot.mOverlayQuadCount = quadCount;
          writeSlot.mOverlayQuads = resolvedQuads;
          writeSlot.mEyeMode = request.mEyeMode;
          writeSlot.mLeftPose = request.mLeftPose;
          writeSlot.mRightPose = request.mRightPose;
          writeSlot.mLeftFov = request.mLeftFov;
          writeSlot.mRightFov = request.mRightFov;
          writeSlot.mLeftRect = request.mLeftRect;
          writeSlot.mRightRect = request.mRightRect;
          writeSlot.mLeftTexW =
            (leftInfo.mWidth > 0u) ? leftInfo.mWidth : request.mTargetWidth;
          writeSlot.mLeftTexH =
            (leftInfo.mHeight > 0u) ? leftInfo.mHeight : request.mTargetHeight;
          writeSlot.mRightTexW =
            (rightInfo.mWidth > 0u) ? rightInfo.mWidth : request.mTargetWidth;
          writeSlot.mRightTexH =
            (rightInfo.mHeight > 0u) ? rightInfo.mHeight : request.mTargetHeight;
          writeSlot.mHasRightEye = request.mHasRightEye;
          writeSlot.mPending = true;
          mLastMirrorSubmitMs = nowMs;
        }
      }
    }
  }

  return producedFrame;
}

SHM::Reader& OpenXRVulkanKneeboard::GetSHM() { return *mSHM; }

}// namespace VDXROVR
