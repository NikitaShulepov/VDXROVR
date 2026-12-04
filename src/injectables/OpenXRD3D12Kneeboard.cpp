// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.

#include "OpenXRD3D12Kneeboard.hpp"

#include "OpenXRD3D11Kneeboard.hpp"
#include "OpenXRNext.hpp"

#include <VDXROVR/config.hpp>
#include <VDXROVR/dprint.hpp>
#include <VDXROVR/tracing.hpp>

#include <shims/winrt/base.h>

#include <d3d11.h>
#include <d3d12.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include <d3d11on12.h>

#include <directxtk12/RenderTargetState.h>
#include <directxtk12/ResourceUploadBatch.h>

#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr_platform.h>

namespace VDXROVR {

OpenXRD3D12Kneeboard::OpenXRD3D12Kneeboard(
  XrInstance instance,
  XrSystemId systemID,
  XrSession session,
  OpenXRRuntimeID runtimeID,
  const std::shared_ptr<OpenXRNext>& next,
  const XrGraphicsBindingD3D12KHR& binding)
  : OpenXRKneeboard(instance, systemID, session, runtimeID, next) {
  dprint("{}", __FUNCTION__);

  mGraphicsMemory = std::make_unique<DirectX::GraphicsMemory>(binding.device);

  mDevice.copy_from(binding.device);
  mCommandQueue.copy_from(binding.queue);
  mRenderer = std::make_unique<D3D12::Renderer>(
    mDevice.get(), mCommandQueue.get(), DXGI_FORMAT_B8G8R8A8_UNORM);

  mSHM = std::make_unique<SHM::D3D12::Reader>(
    SHM::ConsumerKind::OpenXR_D3D12, mDevice.get(), mCommandQueue.get());
}

OpenXRD3D12Kneeboard::~OpenXRD3D12Kneeboard() {
  TraceLoggingWrite(gTraceProvider, "~OpenXRD3D12Kneeboard()");
  this->OnMirrorConsumerInactive();
  if (mMirrorFenceEvent) {
    CloseHandle(mMirrorFenceEvent);
    mMirrorFenceEvent = nullptr;
  }
}

XrSwapchain OpenXRD3D12Kneeboard::CreateSwapchain(
  XrSession session,
  const PixelSize& size) {
  dprint("{}", __FUNCTION__);
  VDXROVR_TraceLoggingScope("OpenXRD3D12Kneeboard::CreateSwapchain");

  auto oxr = this->GetOpenXR();

  auto formats = OpenXRD3D11Kneeboard::GetDXGIFormats(oxr, session);
  dprint(
    "Creating swapchain with format {}",
    static_cast<INT>(formats.mTextureFormat));

  XrSwapchainCreateInfo swapchainInfo {
    .type = XR_TYPE_SWAPCHAIN_CREATE_INFO,
    .usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT,
    .format = formats.mTextureFormat,
    .sampleCount = 1,
    .width = size.mWidth,
    .height = size.mHeight,
    .faceCount = 1,
    .arraySize = 1,
    .mipCount = 1,
  };

  XrSwapchain swapchain {nullptr};

  auto nextResult = oxr->xrCreateSwapchain(session, &swapchainInfo, &swapchain);
  if (nextResult != XR_SUCCESS) {
    dprint("Failed to create swapchain: {}", nextResult);
    return nullptr;
  }

  uint32_t imageCount = 0;
  nextResult =
    oxr->xrEnumerateSwapchainImages(swapchain, 0, &imageCount, nullptr);
  if (imageCount == 0 || nextResult != XR_SUCCESS) {
    dprint("No images in swapchain: {}", nextResult);
    return nullptr;
  }

  dprint("{} images in swapchain", imageCount);

  std::vector<XrSwapchainImageD3D12KHR> images;
  images.resize(
    imageCount,
    XrSwapchainImageD3D12KHR {
      .type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR,
    });

  nextResult = oxr->xrEnumerateSwapchainImages(
    swapchain,
    imageCount,
    &imageCount,
    reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
  if (nextResult != XR_SUCCESS) {
    dprint("Failed to enumerate images in swapchain: {}", nextResult);
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  if (images.at(0).type != XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR) {
    dprint("Swap chain is not a D3D12 swapchain");
    VDXROVR_BREAK;
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  this->ReleaseSwapchainResources(swapchain);
  mSwapchainResources.emplace(
    swapchain,
    SwapchainResources {
      .mDimensions = size,
      .mRenderTargetViewHeap =
        {mDevice.get(),
         D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
         D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
         imageCount},
    });

  static std::atomic<uint64_t> sSwapChainCount;
  const auto thisSwapchain = sSwapChainCount++;

  auto& sr = mSwapchainResources.at(swapchain);
  std::vector<winrt::com_ptr<ID3D12Resource>> overlayTexList;
  overlayTexList.reserve(images.size());
  for (const auto& image: images) {
    const auto imageIndex = sr.mBufferResources.size();
    sr.mBufferResources.push_back({
      mDevice.get(),
      image.texture,
      sr.mRenderTargetViewHeap.GetCpuHandle(imageIndex),
      formats.mRenderTargetViewFormat,
    });
    winrt::com_ptr<ID3D12Resource> refTex;
    refTex.copy_from(image.texture);
    overlayTexList.push_back(std::move(refTex));
    image.texture->SetName(
      std::format(
        L"VDXROVR D3D12 OpenXR swapchain #{} subimage #{}",
        thisSwapchain,
        imageIndex)
        .c_str());
  }
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    mOverlaySwapchainImages[VRMirrorHandleToUInt64(swapchain)] =
      std::move(overlayTexList);
  }

  return swapchain;
}

void OpenXRD3D12Kneeboard::ReleaseSwapchainResources(XrSwapchain swapchain) {
  const auto key = VRMirrorHandleToUInt64(swapchain);
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    mOverlaySwapchainImages.erase(key);
    mDestroyedSwapchainKeys.push_back(key);
  }
  if (!mSwapchainResources.contains(swapchain)) {
    return;
  }
  if (mDevice && mCommandQueue) {
    winrt::com_ptr<ID3D12Fence> syncFence;
    if (SUCCEEDED(mDevice->CreateFence(
          0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(syncFence.put())))) {
      if (SUCCEEDED(mCommandQueue->Signal(syncFence.get(), 1))) {
        HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (evt) {
          if (SUCCEEDED(syncFence->SetEventOnCompletion(1, evt))) {
            WaitForSingleObject(evt, 2000u);
          }
          CloseHandle(evt);
        }
      }
    }
  }
  mSwapchainResources.erase(swapchain);
}

void OpenXRD3D12Kneeboard::RenderLayers(
  XrSwapchain swapchain,
  uint32_t swapchainTextureIndex,
  SHM::Frame frame,
  const std::span<SHM::LayerSprite>& layers) {
  VDXROVR_TraceLoggingScope("OpenXRD3D12Kneeboard::RenderLayers()");

  const auto srIt = mSwapchainResources.find(swapchain);
  if (srIt == mSwapchainResources.end()) [[unlikely]] {
    return;
  }
  mRenderer->RenderLayers(
    srIt->second,
    swapchainTextureIndex,
    mSHM->Map(std::move(frame)),
    layers,
    RenderMode::ClearAndRender);
  mGraphicsMemory->Commit(mCommandQueue.get());
}

namespace {

uint8_t HalfFloatToByte(const uint16_t h) noexcept {
  const uint32_t sign = (h >> 15) & 0x1u;
  if (sign != 0u) {
    return 0u;
  }
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  if (exp == 0u) {
    return 0u;
  }
  if (exp == 31u) {
    return 255u;
  }
  const uint32_t bits = ((exp + (127u - 15u)) << 23) | (mant << 13);
  float f = 0.0f;
  std::memcpy(&f, &bits, sizeof(f));
  f = std::clamp(f, 0.0f, 1.0f);
  return static_cast<uint8_t>(std::lround(std::pow(f, 1.0f / 2.2f) * 255.0f));
}

void ConvertDownscaleRegionToBGRA8(
  const uint8_t* srcData,
  const uint32_t srcW,
  const uint32_t srcH,
  const uint32_t rowPitch,
  const DXGI_FORMAT fmt,
  const XrRect2Di& eyeRect,
  uint8_t* outData,
  const uint32_t outStridePixels,
  const uint32_t dstOffsetX,
  const uint32_t dstRegionW,
  const uint32_t dstH) {
  if (
    !srcData || !outData || srcW == 0u || srcH == 0u || dstRegionW == 0u
    || dstH == 0u) {
    return;
  }

  const int32_t rx = std::clamp(eyeRect.offset.x, 0, static_cast<int32_t>(srcW));
  const int32_t ry = std::clamp(eyeRect.offset.y, 0, static_cast<int32_t>(srcH));
  const int32_t rw = (eyeRect.extent.width > 0)
    ? std::clamp(eyeRect.extent.width, 1, static_cast<int32_t>(srcW) - rx)
    : static_cast<int32_t>(srcW) - rx;
  const int32_t rh = (eyeRect.extent.height > 0)
    ? std::clamp(eyeRect.extent.height, 1, static_cast<int32_t>(srcH) - ry)
    : static_cast<int32_t>(srcH) - ry;

  const float targetAspect =
    static_cast<float>(dstRegionW) / static_cast<float>(dstH);
  const float srcAspect = static_cast<float>(rw) / static_cast<float>(rh);
  int32_t cropX = rx;
  int32_t cropY = ry;
  int32_t cropW = rw;
  int32_t cropH = rh;
  if (srcAspect > targetAspect) {
    cropW = (std::max)(1, static_cast<int32_t>(std::lround(rh * targetAspect)));
    cropX = rx + ((rw - cropW) / 2);
  } else if (srcAspect < targetAspect) {
    cropH = (std::max)(1, static_cast<int32_t>(std::lround(rw / targetAspect)));
    cropY = ry + ((rh - cropH) / 2);
  }

  const bool isRgba16F = (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT
    || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS);
  const bool isRgba8 = (fmt == DXGI_FORMAT_R8G8B8A8_UNORM
    || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    || fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS);
  const bool isR10G10B10A2 = (fmt == DXGI_FORMAT_R10G10B10A2_UNORM
    || fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS);
  const uint32_t pixelStride = isRgba16F ? 8u : 4u;
  if (rowPitch < static_cast<uint64_t>(srcW) * pixelStride) {
    return;
  }

  for (uint32_t y = 0u; y < dstH; ++y) {
    const uint32_t sy = static_cast<uint32_t>(
      cropY + static_cast<int32_t>((static_cast<uint64_t>(y) * cropH) / dstH));
    const uint8_t* srcRow = srcData + static_cast<size_t>(sy) * rowPitch;
    uint8_t* dstRow =
      outData + (static_cast<size_t>(y) * outStridePixels + dstOffsetX) * 4u;
    for (uint32_t x = 0u; x < dstRegionW; ++x) {
      const uint32_t sx = static_cast<uint32_t>(
        cropX + static_cast<int32_t>((static_cast<uint64_t>(x) * cropW) / dstRegionW));
      uint8_t b = 0u;
      uint8_t g = 0u;
      uint8_t r = 0u;
      if (isRgba16F) {
        const auto* h = reinterpret_cast<const uint16_t*>(
          srcRow + static_cast<size_t>(sx) * 8u);
        r = HalfFloatToByte(h[0]);
        g = HalfFloatToByte(h[1]);
        b = HalfFloatToByte(h[2]);
      } else if (isR10G10B10A2) {
        const uint32_t p =
          *reinterpret_cast<const uint32_t*>(srcRow + static_cast<size_t>(sx) * 4u);
        r = static_cast<uint8_t>((p & 0x3FFu) >> 2);
        g = static_cast<uint8_t>(((p >> 10) & 0x3FFu) >> 2);
        b = static_cast<uint8_t>(((p >> 20) & 0x3FFu) >> 2);
      } else if (isRgba8) {
        const uint8_t* px = srcRow + static_cast<size_t>(sx) * 4u;
        r = px[0];
        g = px[1];
        b = px[2];
      } else {
        const uint8_t* px = srcRow + static_cast<size_t>(sx) * 4u;
        b = px[0];
        g = px[1];
        r = px[2];
      }
      uint8_t* out = dstRow + static_cast<size_t>(x) * 4u;
      out[0] = b;
      out[1] = g;
      out[2] = r;
      out[3] = 255u;
    }
  }
}

void SampleD3D12PixelBGRA8(
  const uint8_t* srcRow,
  const uint32_t sx,
  const bool isRgba16F,
  const bool isR10G10B10A2,
  const bool isRgba8,
  uint8_t& outB,
  uint8_t& outG,
  uint8_t& outR) noexcept {
  if (isRgba16F) {
    const auto* h =
      reinterpret_cast<const uint16_t*>(srcRow + static_cast<size_t>(sx) * 8u);
    outR = HalfFloatToByte(h[0]);
    outG = HalfFloatToByte(h[1]);
    outB = HalfFloatToByte(h[2]);
  } else if (isR10G10B10A2) {
    const uint32_t p =
      *reinterpret_cast<const uint32_t*>(srcRow + static_cast<size_t>(sx) * 4u);
    outR = static_cast<uint8_t>((p & 0x3FFu) >> 2);
    outG = static_cast<uint8_t>(((p >> 10) & 0x3FFu) >> 2);
    outB = static_cast<uint8_t>(((p >> 20) & 0x3FFu) >> 2);
  } else if (isRgba8) {
    const uint8_t* px = srcRow + static_cast<size_t>(sx) * 4u;
    outR = px[0];
    outG = px[1];
    outB = px[2];
  } else {
    const uint8_t* px = srcRow + static_cast<size_t>(sx) * 4u;
    outB = px[0];
    outG = px[1];
    outR = px[2];
  }
}

void CompositeBlendedEyesD3D12(
  const uint8_t* leftData,
  const uint32_t leftSrcW,
  const uint32_t leftSrcH,
  const uint32_t leftRowPitch,
  const DXGI_FORMAT leftFmt,
  const XrRect2Di& leftRect,
  const uint8_t* rightData,
  const uint32_t rightSrcW,
  const uint32_t rightSrcH,
  const uint32_t rightRowPitch,
  const DXGI_FORMAT rightFmt,
  const XrRect2Di& rightRect,
  const OpenXRMirror::BlendLayout& layout,
  uint8_t* outData,
  const uint32_t dstW,
  const uint32_t dstH) noexcept {
  if (!leftData || !outData || leftSrcW == 0u || leftSrcH == 0u || dstW == 0u || dstH == 0u) {
    return;
  }
  const uint8_t* rData = rightData ? rightData : leftData;
  const uint32_t rSrcW = rightData ? rightSrcW : leftSrcW;
  const uint32_t rSrcH = rightData ? rightSrcH : leftSrcH;
  const uint32_t rPitch = rightData ? rightRowPitch : leftRowPitch;
  const DXGI_FORMAT rFmt = rightData ? rightFmt : leftFmt;

  const auto clampRect = [](const XrRect2Di& r, const uint32_t w, const uint32_t h) noexcept {
    const int32_t rx = std::clamp(r.offset.x, 0, static_cast<int32_t>(w) - 1);
    const int32_t ry = std::clamp(r.offset.y, 0, static_cast<int32_t>(h) - 1);
    const int32_t rw = (r.extent.width > 0)
      ? std::clamp(r.extent.width, 1, static_cast<int32_t>(w) - rx)
      : (std::max)(1, static_cast<int32_t>(w) - rx);
    const int32_t rh = (r.extent.height > 0)
      ? std::clamp(r.extent.height, 1, static_cast<int32_t>(h) - ry)
      : (std::max)(1, static_cast<int32_t>(h) - ry);
    return XrRect2Di {{rx, ry}, {rw, rh}};
  };

  const XrRect2Di lCrop = clampRect(leftRect, leftSrcW, leftSrcH);
  const XrRect2Di rCrop = clampRect(rightRect, rSrcW, rSrcH);

  const bool l16F = (leftFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
  const bool l10 = (leftFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
  const bool lRgba8 = (leftFmt == DXGI_FORMAT_R8G8B8A8_UNORM
    || leftFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    || leftFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS);

  const bool r16F = (rFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
  const bool r10 = (rFmt == DXGI_FORMAT_R10G10B10A2_UNORM);
  const bool rRgba8 = (rFmt == DXGI_FORMAT_R8G8B8A8_UNORM
    || rFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    || rFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS);

  const int32_t lDstW = (std::max)(1, layout.mLeftDst.mDstX1 - layout.mLeftDst.mDstX0);
  const int32_t lDstH = (std::max)(1, layout.mLeftDst.mDstY1 - layout.mLeftDst.mDstY0);
  const int32_t rDstW = (std::max)(1, layout.mRightDst.mDstX1 - layout.mRightDst.mDstX0);
  const int32_t rDstH = (std::max)(1, layout.mRightDst.mDstY1 - layout.mRightDst.mDstY0);
  const int32_t wI = static_cast<int32_t>(dstW);
  const int32_t f0 = std::clamp(layout.mFeatherX0, 0, wI);
  const int32_t f1 = std::clamp(layout.mFeatherX1, f0, wI);
  const int32_t fSpan = f1 - f0;
  const float invFeatherW = (fSpan > 0) ? (1.0f / static_cast<float>(fSpan)) : 0.0f;

  // Precompute 1D source-X and feather weight LUTs once per frame (eliminates
  // >2 million 64-bit integer divisions per 1080p frame on the VR thread).
  std::array<uint32_t, kVRMirrorMaxWidth> lSrcXLut {};
  std::array<uint32_t, kVRMirrorMaxWidth> rSrcXLut {};
  const uint32_t lutW = (std::min)(dstW, kVRMirrorMaxWidth);
  for (uint32_t x = 0u; x < lutW; ++x) {
    const int32_t xi = static_cast<int32_t>(x);
    lSrcXLut[x] = static_cast<uint32_t>(std::clamp(
      lCrop.offset.x
        + static_cast<int32_t>(
          (static_cast<int64_t>(xi - layout.mLeftDst.mDstX0) * lCrop.extent.width) / lDstW),
      0,
      static_cast<int32_t>(leftSrcW) - 1));
    rSrcXLut[x] = static_cast<uint32_t>(std::clamp(
      rCrop.offset.x
        + static_cast<int32_t>(
          (static_cast<int64_t>(xi - layout.mRightDst.mDstX0) * rCrop.extent.width) / rDstW),
      0,
      static_cast<int32_t>(rSrcW) - 1));
  }
  std::array<uint16_t, 128> featherLut {};
  const int32_t lutFCount = (std::min)(fSpan, static_cast<int32_t>(featherLut.size()));
  for (int32_t fi = 0; fi < lutFCount; ++fi) {
    const float t = (static_cast<float>(fi) + 0.5f) * invFeatherW;
    featherLut[static_cast<size_t>(fi)] = static_cast<uint16_t>(
      (OpenXRMirror::Smoothstep01(t) * 256.0f) + 0.5f);
  }

  for (uint32_t y = 0u; y < dstH; ++y) {
    const int32_t yi = static_cast<int32_t>(y);
    const bool inLY = (yi >= layout.mLeftDst.mDstY0 && yi < layout.mLeftDst.mDstY1);
    const bool inRY = (yi >= layout.mRightDst.mDstY0 && yi < layout.mRightDst.mDstY1);
    const uint8_t* lRow = nullptr;
    if (inLY) {
      const uint32_t sy = static_cast<uint32_t>(std::clamp(
        lCrop.offset.y
          + static_cast<int32_t>(
            (static_cast<int64_t>(yi - layout.mLeftDst.mDstY0) * lCrop.extent.height)
            / lDstH),
        0,
        static_cast<int32_t>(leftSrcH) - 1));
      lRow = leftData + static_cast<size_t>(sy) * leftRowPitch;
    }
    const uint8_t* rRow = nullptr;
    if (inRY) {
      const uint32_t sy = static_cast<uint32_t>(std::clamp(
        rCrop.offset.y
          + static_cast<int32_t>(
            (static_cast<int64_t>(yi - layout.mRightDst.mDstY0) * rCrop.extent.height)
            / rDstH),
        0,
        static_cast<int32_t>(rSrcH) - 1));
      rRow = rData + static_cast<size_t>(sy) * rPitch;
    }

    uint8_t* dstRow = outData + static_cast<size_t>(y) * dstW * 4u;
    for (uint32_t x = 0u; x < lutW; ++x) {
      const int32_t xi = static_cast<int32_t>(x);
      const bool hasL = lRow && (xi >= layout.mLeftDst.mDstX0 && xi < layout.mLeftDst.mDstX1);
      const bool hasR = rRow && (xi >= layout.mRightDst.mDstX0 && xi < layout.mRightDst.mDstX1);
      uint8_t b = 20u;
      uint8_t g = 13u;
      uint8_t r = 10u;

      if (hasL && !hasR) {
        SampleD3D12PixelBGRA8(lRow, lSrcXLut[x], l16F, l10, lRgba8, b, g, r);
      } else if (!hasL && hasR) {
        SampleD3D12PixelBGRA8(rRow, rSrcXLut[x], r16F, r10, rRgba8, b, g, r);
      } else if (hasL && hasR) {
        if (xi < f0 || (f1 <= f0 && !layout.mRightDominant)) {
          SampleD3D12PixelBGRA8(lRow, lSrcXLut[x], l16F, l10, lRgba8, b, g, r);
        } else if (xi >= f1) {
          SampleD3D12PixelBGRA8(rRow, rSrcXLut[x], r16F, r10, rRgba8, b, g, r);
        } else {
          uint8_t lb = 0u, lg = 0u, lr = 0u;
          uint8_t rb = 0u, rg = 0u, rr = 0u;
          SampleD3D12PixelBGRA8(lRow, lSrcXLut[x], l16F, l10, lRgba8, lb, lg, lr);
          SampleD3D12PixelBGRA8(rRow, rSrcXLut[x], r16F, r10, rRgba8, rb, rg, rr);
          const int32_t fi = xi - f0;
          const uint32_t wR = (fi < lutFCount)
            ? static_cast<uint32_t>(featherLut[static_cast<size_t>(fi)])
            : static_cast<uint32_t>(
                (OpenXRMirror::Smoothstep01((static_cast<float>(fi) + 0.5f) * invFeatherW) * 256.0f) + 0.5f);
          const uint32_t wL = 256u - wR;
          b = static_cast<uint8_t>((lb * wL + rb * wR + 128u) >> 8);
          g = static_cast<uint8_t>((lg * wL + rg * wR + 128u) >> 8);
          r = static_cast<uint8_t>((lr * wL + rr * wR + 128u) >> 8);
        }
      }

      uint8_t* out = dstRow + static_cast<size_t>(x) * 4u;
      out[0] = b;
      out[1] = g;
      out[2] = r;
      out[3] = 255u;
    }
  }
}

}// namespace

void OpenXRD3D12Kneeboard::OnAppSwapchainCreated(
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

  // Record metadata only; defer xrEnumerateSwapchainImages until a mirror
  // consumer is attached so we never interfere with VDXR swapchain init.
  TrackedAppSwapchain tracked {};
  tracked.mSwapchain = swapchain;
  tracked.mWidth = createInfo.width;
  tracked.mHeight = createInfo.height;
  tracked.mArraySize = (std::max)(1u, createInfo.arraySize);
  tracked.mFormat = static_cast<DXGI_FORMAT>(createInfo.format);
  if (
    (createInfo.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) == 0u
    && (createInfo.usageFlags & XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT) != 0u) {
    tracked.mExpectedState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  } else {
    // Per OpenXR XR_KHR_D3D12_enable, released color swapchain images are
    // guaranteed to be in D3D12_RESOURCE_STATE_RENDER_TARGET.
    tracked.mExpectedState = D3D12_RESOURCE_STATE_RENDER_TARGET;
  }

  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains[VRMirrorHandleToUInt64(swapchain)] = std::move(tracked);
}

void OpenXRD3D12Kneeboard::OnAppSwapchainDestroyed(const XrSwapchain swapchain) {
  const uint64_t key = VRMirrorHandleToUInt64(swapchain);
  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains.erase(key);
  if (mDestroyedSwapchainKeys.size() < 256u) {
    mDestroyedSwapchainKeys.push_back(key);
  }
}

void OpenXRD3D12Kneeboard::OnAppSwapchainImageAcquired(
  const XrSwapchain swapchain,
  const uint32_t imageIndex) {
  if (!static_cast<bool>(swapchain)) {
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

void OpenXRD3D12Kneeboard::OnAppSwapchainImageReleased(
  const XrSwapchain swapchain) {
  if (!static_cast<bool>(swapchain)) {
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

void OpenXRD3D12Kneeboard::OnEndFrameComplete() noexcept {
  std::scoped_lock lock(mAppSwapchainsMutex);
  ++mEndFrameEpoch;
}

void OpenXRD3D12Kneeboard::WaitForMirrorFence() noexcept {
  if (mMirrorFence && mMirrorFenceEvent && mMirrorFenceCounter > 0u) {
    if (mMirrorFence->GetCompletedValue() < mMirrorFenceCounter) {
      if (SUCCEEDED(mMirrorFence->SetEventOnCompletion(
            mMirrorFenceCounter, mMirrorFenceEvent))) {
        WaitForSingleObject(mMirrorFenceEvent, 1000u);
      }
    }
  }
}

void OpenXRD3D12Kneeboard::EnsureSwapchainImagesEnumerated(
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
  std::vector<XrSwapchainImageD3D12KHR> images(
    imageCount,
    XrSwapchainImageD3D12KHR {.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
  if (XR_FAILED(oxr->xrEnumerateSwapchainImages(
        swapchain,
        imageCount,
        &imageCount,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
    return;
  }

  std::vector<winrt::com_ptr<ID3D12Resource>> comImages;
  comImages.reserve(imageCount);
  D3D12_RESOURCE_DESC firstDesc {};
  bool hasFirstDesc = false;
  for (const auto& img : images) {
    winrt::com_ptr<ID3D12Resource> ptr;
    ptr.copy_from(img.texture);
    if (ptr && !hasFirstDesc) {
      firstDesc = ptr->GetDesc();
      hasFirstDesc = true;
    }
    comImages.push_back(std::move(ptr));
  }

  std::scoped_lock lock(mAppSwapchainsMutex);
  auto& entry = mAppSwapchains[key];
  entry.mSwapchain = swapchain;
  if (hasFirstDesc) {
    if (entry.mWidth == 0u) {
      entry.mWidth = static_cast<uint32_t>(firstDesc.Width);
    }
    if (entry.mHeight == 0u) {
      entry.mHeight = firstDesc.Height;
    }
    if (entry.mFormat == DXGI_FORMAT_UNKNOWN) {
      entry.mFormat = firstDesc.Format;
    }
    entry.mArraySize = (std::max)(1u, static_cast<uint32_t>(firstDesc.DepthOrArraySize));
  }
  entry.mImages = std::move(comImages);
  entry.mEnumerated = true;
}

void OpenXRD3D12Kneeboard::OnMirrorConsumerInactive() {
  this->WaitForMirrorFence();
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
  mMirrorCmdList = nullptr;
  mMirrorFence = nullptr;
  mMirrorFenceCounter = 0u;
  mMirrorSlotHead = 0u;
  mLastMirrorSubmitMs = 0u;
  mMirrorBusyUntilMs = 0u;
  mQuadCpuCache.clear();
  mQuadCacheTick = 0u;
  mLastProjBgra.clear();
  mLastProjWidth = 0u;
  mLastProjHeight = 0u;
  mLastProjTimestampMs = 0u;
}

bool OpenXRD3D12Kneeboard::EnsureMirrorReadbackSlot(
  MirrorReadbackSlot& slot,
  const uint64_t requiredBytes) noexcept {
  if (!mMirrorFence) {
    if (FAILED(mDevice->CreateFence(
          0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(mMirrorFence.put())))) {
      return false;
    }
    if (!mMirrorFenceEvent) {
      mMirrorFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
  }
  if (!slot.mAllocator) {
    if (FAILED(mDevice->CreateCommandAllocator(
          D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.mAllocator.put())))) {
      return false;
    }
  }
  if (!mMirrorCmdList) {
    if (FAILED(mDevice->CreateCommandList(
          0u,
          D3D12_COMMAND_LIST_TYPE_DIRECT,
          slot.mAllocator.get(),
          nullptr,
          IID_PPV_ARGS(mMirrorCmdList.put())))) {
      return false;
    }
    mMirrorCmdList->Close();
  }
  if (!slot.mReadbackBuffer || slot.mBufferBytes < requiredBytes) {
    slot.mReadbackBuffer = nullptr;
    D3D12_HEAP_PROPERTIES heapProps {};
    heapProps.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = requiredBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(mDevice->CreateCommittedResource(
          &heapProps,
          D3D12_HEAP_FLAG_NONE,
          &bufDesc,
          D3D12_RESOURCE_STATE_COPY_DEST,
          nullptr,
          IID_PPV_ARGS(slot.mReadbackBuffer.put())))) {
      return false;
    }
    slot.mBufferBytes = requiredBytes;
  }
  return true;
}

namespace {

#ifdef VDXROVR_32BIT_BUILD
constexpr size_t kMaxCachedQuadImages = 6u;
#else
constexpr size_t kMaxCachedQuadImages = 16u;
#endif

uint64_t MakeQuadCacheKey(const uint64_t scKey, const uint32_t arrayLayer) noexcept {
  return (scKey * 11400714819323198485ull)
    ^ (static_cast<uint64_t>(arrayLayer) + 0x9e3779b97f4a7c15ull);
}

bool TryDxgiToQuadPixelFormat(
  const DXGI_FORMAT fmt,
  OpenXRMirror::QuadPixelFormat& outFmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      outFmt = OpenXRMirror::QuadPixelFormat::BGRA8;
      return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      outFmt = OpenXRMirror::QuadPixelFormat::RGBA8;
      return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      outFmt = OpenXRMirror::QuadPixelFormat::R10G10B10A2;
      return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      outFmt = OpenXRMirror::QuadPixelFormat::RGBA16F;
      return true;
    default:
      return false;
  }
}

}// namespace

bool OpenXRD3D12Kneeboard::CaptureMirrorFrame(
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

  if (!mDevice || !mCommandQueue) {
    return false;
  }

  // Drain deferred cache evictions on the render thread before touching mQuadCpuCache.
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
  for (uint32_t qi = 0u; qi < request.mOverlayQuadCount; ++qi) {
    const auto& quad = request.mOverlayQuads[qi];
    if (!quad.mIsOwnOverlay && static_cast<bool>(quad.mSwapchain)) {
      this->EnsureSwapchainImagesEnumerated(quad.mSwapchain);
    }
  }

  const auto isIndexAcquired = [](const TrackedAppSwapchain& sc,
                                  const uint32_t idx) noexcept -> bool {
    for (const uint32_t acq : sc.mAcquiredQueue) {
      if (acq == idx) {
        return true;
      }
    }
    return false;
  };

  struct PendingQuadSource {
    winrt::com_ptr<ID3D12Resource> mRes;
    uint64_t mCacheKey {0};
    uint64_t mSwapchainKey {0};
    uint32_t mArrayLayer {0};
    uint64_t mReleaseGeneration {0};
    uint32_t mSubresource {0};
    D3D12_RESOURCE_STATES mState {D3D12_RESOURCE_STATE_RENDER_TARGET};
    D3D12_RESOURCE_DESC mDesc {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT mFootprint {};
    UINT64 mTotalBytes {0};
    OpenXRMirror::QuadPixelFormat mPixelFormat {OpenXRMirror::QuadPixelFormat::BGRA8};
    bool mSharesEyeBarrier {false};
  };

  winrt::com_ptr<ID3D12Resource> leftRes;
  winrt::com_ptr<ID3D12Resource> rightRes;
  winrt::com_ptr<ID3D12Resource> overlayRes;
  DXGI_FORMAT leftFmt = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT rightFmt = DXGI_FORMAT_UNKNOWN;
  D3D12_RESOURCE_STATES leftState = D3D12_RESOURCE_STATE_RENDER_TARGET;
  D3D12_RESOURCE_STATES rightState = D3D12_RESOURCE_STATE_RENDER_TARGET;

  const uint64_t ownOverlayKey = VRMirrorHandleToUInt64(request.mOverlaySwapchain);
  std::array<OpenXRMirror::OverlayQuad, OpenXRMirror::kMaxOverlayQuads> resolvedQuads =
    request.mOverlayQuads;
  const uint32_t quadCount = request.mOverlayQuadCount;
  std::array<PendingQuadSource, OpenXRMirror::kMaxQuadTextures> quadSources {};
  uint32_t quadSourceCount = 0u;
  bool hasUncachedFreshUi = false;

  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    const uint64_t currentEpoch = mEndFrameEpoch;

    // Strict OpenXR D3D12 safety: NEVER issue ResourceBarrier or CopyTextureRegion
    // on an app swapchain image unless the app freshly released that exact index
    // on THIS xrEndFrame epoch and has not re-acquired it. Static/paused swapchains
    // remain owned by the runtime and are served from mQuadCpuCache / mLastProjBgra.
    const auto lookupFreshRes = [&](const XrSwapchain sc,
                                    winrt::com_ptr<ID3D12Resource>& outRes,
                                    DXGI_FORMAT& outFmt,
                                    D3D12_RESOURCE_STATES& outState,
                                    uint64_t& outGen) {
      if (!static_cast<bool>(sc)) {
        return;
      }
      const auto it = mAppSwapchains.find(VRMirrorHandleToUInt64(sc));
      if (it == mAppSwapchains.end() || it->second.mImages.empty()) {
        return;
      }
      const auto& entry = it->second;
      if (!entry.mHasReleased || entry.mLastReleaseEpoch != currentEpoch) {
        return;
      }
      const uint32_t idx = entry.mLastReleasedIndex;
      if (idx >= entry.mImages.size() || isIndexAcquired(entry, idx)) {
        return;
      }
      outRes = entry.mImages[idx];
      outFmt = entry.mFormat;
      outState = entry.mExpectedState;
      outGen = entry.mReleaseGeneration;
    };

    if (request.mHasProjection) {
      uint64_t dummyGen = 0u;
      lookupFreshRes(request.mLeftSwapchain, leftRes, leftFmt, leftState, dummyGen);
      if (static_cast<bool>(request.mRightSwapchain)) {
        lookupFreshRes(request.mRightSwapchain, rightRes, rightFmt, rightState, dummyGen);
      }
    }
    if (request.mHasOverlay && request.mShowOverlays && quadCount > 0u) {
      const auto ovlIt = mOverlaySwapchainImages.find(ownOverlayKey);
      if (
        ovlIt != mOverlaySwapchainImages.end()
        && request.mOverlayImageIndex < ovlIt->second.size()) {
        overlayRes = ovlIt->second[request.mOverlayImageIndex];
      }
    }
    for (uint32_t qi = 0u; qi < quadCount; ++qi) {
      resolvedQuads[qi].mTextureIndex = 0xFFu;
      winrt::com_ptr<ID3D12Resource> qRes;
      DXGI_FORMAT qFmt = DXGI_FORMAT_UNKNOWN;
      D3D12_RESOURCE_STATES qState = D3D12_RESOURCE_STATE_RENDER_TARGET;
      uint32_t qSlice = 0u;
      uint64_t qScKey = 0u;
      uint64_t qGen = 0u;
      if (resolvedQuads[qi].mIsOwnOverlay) {
        qRes = overlayRes;
        qFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        qState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        qSlice = 0u;
        qScKey = ownOverlayKey;
        qGen = currentEpoch;
      } else {
        qScKey = VRMirrorHandleToUInt64(resolvedQuads[qi].mSwapchain);
        qSlice = resolvedQuads[qi].mArrayIndex;
        lookupFreshRes(resolvedQuads[qi].mSwapchain, qRes, qFmt, qState, qGen);
      }
      if (!qRes) {
        continue;
      }
      const D3D12_RESOURCE_DESC qDesc = qRes->GetDesc();
      if (
        qDesc.SampleDesc.Count > 1u || qDesc.Width == 0u || qDesc.Height == 0u
        || qSlice >= static_cast<uint32_t>(qDesc.DepthOrArraySize)) {
        continue;
      }
      const DXGI_FORMAT effFmt =
        (qFmt != DXGI_FORMAT_UNKNOWN) ? qFmt : qDesc.Format;
      OpenXRMirror::QuadPixelFormat quadPixFmt = OpenXRMirror::QuadPixelFormat::BGRA8;
      if (!TryDxgiToQuadPixelFormat(effFmt, quadPixFmt)) {
        continue;
      }
      const uint32_t qSub = qSlice * qDesc.MipLevels;
      const uint64_t cacheKey = MakeQuadCacheKey(qScKey, qSlice);
      if (
        !resolvedQuads[qi].mIsOwnOverlay
        && mQuadCpuCache.find(cacheKey) == mQuadCpuCache.end()) {
        hasUncachedFreshUi = true;
      }
      uint8_t foundIdx = 0xFFu;
      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (
          quadSources[ti].mRes.get() == qRes.get()
          && quadSources[ti].mSubresource == qSub) {
          foundIdx = static_cast<uint8_t>(ti);
          break;
        }
      }
      if (foundIdx == 0xFFu && quadSourceCount < OpenXRMirror::kMaxQuadTextures) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT qFp {};
        UINT qRows = 0u;
        UINT64 qRowSize = 0u;
        UINT64 qBytes = 0u;
        mDevice->GetCopyableFootprints(
          &qDesc, qSub, 1u, 0u, &qFp, &qRows, &qRowSize, &qBytes);
        if (qBytes > 0u) {
          quadSources[quadSourceCount] = PendingQuadSource {
            .mRes = qRes,
            .mCacheKey = cacheKey,
            .mSwapchainKey = qScKey,
            .mArrayLayer = qSlice,
            .mReleaseGeneration = qGen,
            .mSubresource = qSub,
            .mState = qState,
            .mDesc = qDesc,
            .mFootprint = qFp,
            .mTotalBytes = qBytes,
            .mPixelFormat = quadPixFmt,
            .mSharesEyeBarrier = false,
          };
          foundIdx = static_cast<uint8_t>(quadSourceCount++);
        }
      }
      resolvedQuads[qi].mTextureIndex = foundIdx;
    }
  }

  if (!rightRes) {
    rightRes = leftRes;
    rightFmt = leftFmt;
    rightState = leftState;
  }
  const bool hasProjRes = static_cast<bool>(leftRes);
  const bool isBoth = hasProjRes && IsVRMirrorDualEyeMode(request.mEyeMode) && rightRes;
  const bool useRight = (request.mEyeMode == VRMirrorEyeMode::Right);
  ID3D12Resource* primaryRes =
    hasProjRes ? ((isBoth || !useRight) ? leftRes.get() : rightRes.get()) : nullptr;
  const DXGI_FORMAT primaryFmt = (isBoth || !useRight) ? leftFmt : rightFmt;
  const D3D12_RESOURCE_STATES primaryState =
    (isBoth || !useRight) ? leftState : rightState;
  const uint32_t primarySlice =
    (isBoth || !useRight) ? request.mLeftArrayIndex : request.mRightArrayIndex;
  const XrRect2Di primaryRect =
    (isBoth || !useRight) ? request.mLeftRect : request.mRightRect;

  D3D12_RESOURCE_DESC resDesc {};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
  UINT64 totalBytes = 0u;
  uint32_t subresource = 0u;
  bool validProjRes = hasProjRes;
  if (validProjRes) {
    resDesc = primaryRes->GetDesc();
    if (resDesc.SampleDesc.Count > 1u) {
      validProjRes = false;
    } else {
      outSourceWidth = static_cast<uint32_t>(resDesc.Width);
      outSourceHeight = resDesc.Height;
      subresource =
        (std::min)(primarySlice, static_cast<uint32_t>(resDesc.DepthOrArraySize - 1u))
        * resDesc.MipLevels;
      UINT numRows = 0u;
      UINT64 rowSize = 0u;
      mDevice->GetCopyableFootprints(
        &resDesc, subresource, 1u, 0u, &footprint, &numRows, &rowSize, &totalBytes);
      if (totalBytes == 0u) {
        validProjRes = false;
      }
    }
  }
  if (!validProjRes) {
    outSourceWidth = (mLastProjWidth > 0u) ? mLastProjWidth : request.mTargetWidth;
    outSourceHeight = (mLastProjHeight > 0u) ? mLastProjHeight : request.mTargetHeight;
  }

  D3D12_RESOURCE_DESC rightDesc {};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT rightFootprint {};
  UINT64 rightTotalBytes = 0u;
  uint32_t rightSubresource = 0u;
  bool rightSameBuffer = false;
  bool validBoth = validProjRes && isBoth;
  if (validBoth) {
    rightDesc = rightRes->GetDesc();
    if (rightDesc.SampleDesc.Count > 1u) {
      validBoth = false;
    } else {
      rightSubresource =
        (std::min)(
          request.mRightArrayIndex,
          static_cast<uint32_t>(rightDesc.DepthOrArraySize - 1u))
        * rightDesc.MipLevels;
      rightSameBuffer =
        (rightRes.get() == leftRes.get() && rightSubresource == subresource);
      if (!rightSameBuffer) {
        UINT rRows = 0u;
        UINT64 rRowSize = 0u;
        mDevice->GetCopyableFootprints(
          &rightDesc,
          rightSubresource,
          1u,
          0u,
          &rightFootprint,
          &rRows,
          &rRowSize,
          &rightTotalBytes);
        if (rightTotalBytes == 0u) {
          validBoth = false;
        }
      }
    }
  }

  for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
    const auto& qs = quadSources[ti];
    if (
      (validProjRes && qs.mRes.get() == primaryRes && qs.mSubresource == subresource)
      || (validBoth && !rightSameBuffer && qs.mRes.get() == rightRes.get()
          && qs.mSubresource == rightSubresource)) {
      quadSources[ti].mSharesEyeBarrier = true;
    }
  }

  const uint64_t nowMs = GetTickCount64();

  const auto storeQuadInCache = [&](const QuadReadbackEntry& qe, const uint8_t* ptr) {
    if (!ptr || qe.mWidth == 0u || qe.mHeight == 0u || qe.mRowPitch == 0u || qe.mCacheKey == 0u) {
      return;
    }
    const size_t byteCount = static_cast<size_t>(qe.mRowPitch) * qe.mHeight;
    if (byteCount == 0u || byteCount > qe.mBufferBytes) {
      return;
    }
    auto it = mQuadCpuCache.find(qe.mCacheKey);
    if (it == mQuadCpuCache.end() && mQuadCpuCache.size() >= kMaxCachedQuadImages) {
      auto oldestIt = mQuadCpuCache.begin();
      for (auto cit = mQuadCpuCache.begin(); cit != mQuadCpuCache.end(); ++cit) {
        if (cit->second.mLastUsedTick < oldestIt->second.mLastUsedTick) {
          oldestIt = cit;
        }
      }
      if (oldestIt != mQuadCpuCache.end()) {
        mQuadCpuCache.erase(oldestIt);
      }
    }
    auto& cached = mQuadCpuCache[qe.mCacheKey];
    cached.mSwapchainKey = qe.mSwapchainKey;
    cached.mArrayLayer = qe.mArrayLayer;
    cached.mReleaseGeneration = qe.mReleaseGeneration;
    cached.mLastUsedTick = ++mQuadCacheTick;
    cached.mWidth = qe.mWidth;
    cached.mHeight = qe.mHeight;
    cached.mRowPitch = qe.mRowPitch;
    cached.mPixelFormat = qe.mPixelFormat;
    cached.mBytes.resize(byteCount);
    std::memcpy(cached.mBytes.data(), ptr, byteCount);
    cached.mOpaqueBounds = OpenXRMirror::ComputeOpaqueContentBounds(
      cached.mBytes.data(),
      cached.mWidth,
      cached.mHeight,
      cached.mRowPitch,
      cached.mPixelFormat,
      OpenXRMirror::LayerBlendMode::Premultiplied);
  };

  const auto compositeCachedQuads = [&](
                                      std::vector<uint8_t>& targetBgra,
                                      const uint32_t targetW,
                                      const uint32_t targetH,
                                      const std::span<const OpenXRMirror::MirrorViewCamera>& cams,
                                      const OpenXRMirror::OverlayQuad* quads,
                                      const uint32_t count,
                                      const uint64_t slotOverlayKey) {
    for (uint32_t qi = 0u; qi < count; ++qi) {
      const auto& quad = quads[qi];
      const uint64_t scKey =
        quad.mIsOwnOverlay ? slotOverlayKey : VRMirrorHandleToUInt64(quad.mSwapchain);
      const uint32_t arrayLayer = quad.mIsOwnOverlay ? 0u : quad.mArrayIndex;
      const auto cit = mQuadCpuCache.find(MakeQuadCacheKey(scKey, arrayLayer));
      if (cit == mQuadCpuCache.end() || cit->second.mBytes.empty()) {
        continue;
      }
      cit->second.mLastUsedTick = ++mQuadCacheTick;
      if (
        !cit->second.mOpaqueBounds.mHasContent
        && quad.mBlendMode != OpenXRMirror::LayerBlendMode::Opaque) {
        continue;
      }
      OpenXRMirror::CompositeOverlayQuadBgra(
        targetBgra.data(),
        targetW,
        targetH,
        cit->second.mBytes.data(),
        cit->second.mWidth,
        cit->second.mHeight,
        cit->second.mRowPitch,
        cit->second.mPixelFormat,
        cams,
        quad,
        &cit->second.mOpaqueBounds);
    }
  };

  // Step 1: Drain completed readback slots in strict FIFO order.
  // Always persist every completed quad into mQuadCpuCache so one-shot UI releases
  // are never dropped, but only run eye-blending and quad rasterization ONCE on the
  // newest completed slot to avoid stalling the VR render thread.
  bool producedFrame = false;
  const uint64_t completedFence =
    mMirrorFence ? mMirrorFence->GetCompletedValue() : 0u;
  std::array<uint32_t, 3> completedSlots {};
  uint32_t completedCount = 0u;
  for (uint32_t step = 0u; step < mMirrorSlots.size(); ++step) {
    const uint32_t idx =
      (mMirrorSlotHead + step) % static_cast<uint32_t>(mMirrorSlots.size());
    const auto& readSlot = mMirrorSlots[idx];
    if (!readSlot.mPending || !mMirrorFence || completedFence < readSlot.mFenceValue) {
      break;
    }
    completedSlots[completedCount++] = idx;
  }
  if (completedCount == 0u && mMirrorSlots[mMirrorSlotHead].mPending) {
    mMirrorBusyUntilMs = nowMs + 500u;
  }

  for (uint32_t ci = 0u; ci < completedCount; ++ci) {
    auto& readSlot = mMirrorSlots[completedSlots[ci]];
    const bool isNewest = (ci + 1u == completedCount);

    for (uint32_t ti = 0u; ti < readSlot.mQuadTextureCount; ++ti) {
      auto& qe = readSlot.mQuadTextures[ti];
      if (!qe.mValid || !qe.mBuffer || qe.mWidth == 0u || qe.mHeight == 0u) {
        continue;
      }
      void* ptr = nullptr;
      const D3D12_RANGE qRange {0u, static_cast<SIZE_T>(qe.mBufferBytes)};
      if (SUCCEEDED(qe.mBuffer->Map(0u, &qRange, &ptr)) && ptr) {
        storeQuadInCache(qe, static_cast<const uint8_t*>(ptr));
        const D3D12_RANGE writeRange {0u, 0u};
        qe.mBuffer->Unmap(0u, &writeRange);
      }
    }

    const size_t outPixels =
      static_cast<size_t>(readSlot.mTargetWidth) * readSlot.mTargetHeight;
    if (isNewest && outPixels > 0u) {
      bool readyBase = false;
      if (readSlot.mHasProjection && readSlot.mReadbackBuffer) {
        void* mapped = nullptr;
        const D3D12_RANGE readRange {0u, static_cast<SIZE_T>(readSlot.mBufferBytes)};
        if (SUCCEEDED(readSlot.mReadbackBuffer->Map(0u, &readRange, &mapped)) && mapped) {
          outBgra.resize(outPixels * 4u);
          if (IsVRMirrorBlendedEyeMode(readSlot.mEyeMode)) {
            const bool rightDom =
              (readSlot.mEyeMode == VRMirrorEyeMode::BothRightDominant);
            const auto layout = OpenXRMirror::ComputeBlendLayout(
              readSlot.mLeftFov,
              readSlot.mRightFov,
              readSlot.mLeftOrientation,
              readSlot.mRightOrientation,
              readSlot.mTargetWidth,
              readSlot.mTargetHeight,
              rightDom);
            if (readSlot.mRightSameBuffer) {
              CompositeBlendedEyesD3D12(
                static_cast<const uint8_t*>(mapped),
                readSlot.mSrcWidth,
                readSlot.mSrcHeight,
                readSlot.mRowPitch,
                readSlot.mFormat,
                readSlot.mCropRect,
                static_cast<const uint8_t*>(mapped),
                readSlot.mSrcWidth,
                readSlot.mSrcHeight,
                readSlot.mRowPitch,
                readSlot.mFormat,
                readSlot.mRightCropRect,
                layout,
                outBgra.data(),
                readSlot.mTargetWidth,
                readSlot.mTargetHeight);
            } else if (readSlot.mRightReadbackBuffer) {
              void* mappedR = nullptr;
              const D3D12_RANGE rRange {
                0u, static_cast<SIZE_T>(readSlot.mRightBufferBytes)};
              if (
                SUCCEEDED(readSlot.mRightReadbackBuffer->Map(0u, &rRange, &mappedR))
                && mappedR) {
                CompositeBlendedEyesD3D12(
                  static_cast<const uint8_t*>(mapped),
                  readSlot.mSrcWidth,
                  readSlot.mSrcHeight,
                  readSlot.mRowPitch,
                  readSlot.mFormat,
                  readSlot.mCropRect,
                  static_cast<const uint8_t*>(mappedR),
                  readSlot.mRightSrcWidth,
                  readSlot.mRightSrcHeight,
                  readSlot.mRightRowPitch,
                  readSlot.mRightFormat,
                  readSlot.mRightCropRect,
                  layout,
                  outBgra.data(),
                  readSlot.mTargetWidth,
                  readSlot.mTargetHeight);
                const D3D12_RANGE writeRange {0u, 0u};
                readSlot.mRightReadbackBuffer->Unmap(0u, &writeRange);
              } else {
                ConvertDownscaleRegionToBGRA8(
                  static_cast<const uint8_t*>(mapped),
                  readSlot.mSrcWidth,
                  readSlot.mSrcHeight,
                  readSlot.mRowPitch,
                  readSlot.mFormat,
                  readSlot.mCropRect,
                  outBgra.data(),
                  readSlot.mTargetWidth,
                  0u,
                  readSlot.mTargetWidth,
                  readSlot.mTargetHeight);
              }
            }
          } else if (readSlot.mEyeMode == VRMirrorEyeMode::Both) {
            const uint32_t halfW = readSlot.mTargetWidth / 2u;
            ConvertDownscaleRegionToBGRA8(
              static_cast<const uint8_t*>(mapped),
              readSlot.mSrcWidth,
              readSlot.mSrcHeight,
              readSlot.mRowPitch,
              readSlot.mFormat,
              readSlot.mCropRect,
              outBgra.data(),
              readSlot.mTargetWidth,
              0u,
              halfW,
              readSlot.mTargetHeight);
            if (readSlot.mRightSameBuffer) {
              ConvertDownscaleRegionToBGRA8(
                static_cast<const uint8_t*>(mapped),
                readSlot.mSrcWidth,
                readSlot.mSrcHeight,
                readSlot.mRowPitch,
                readSlot.mFormat,
                readSlot.mRightCropRect,
                outBgra.data(),
                readSlot.mTargetWidth,
                halfW,
                readSlot.mTargetWidth - halfW,
                readSlot.mTargetHeight);
            } else if (readSlot.mRightReadbackBuffer) {
              void* mappedR = nullptr;
              const D3D12_RANGE rRange {
                0u, static_cast<SIZE_T>(readSlot.mRightBufferBytes)};
              if (
                SUCCEEDED(readSlot.mRightReadbackBuffer->Map(0u, &rRange, &mappedR))
                && mappedR) {
                ConvertDownscaleRegionToBGRA8(
                  static_cast<const uint8_t*>(mappedR),
                  readSlot.mRightSrcWidth,
                  readSlot.mRightSrcHeight,
                  readSlot.mRightRowPitch,
                  readSlot.mRightFormat,
                  readSlot.mRightCropRect,
                  outBgra.data(),
                  readSlot.mTargetWidth,
                  halfW,
                  readSlot.mTargetWidth - halfW,
                  readSlot.mTargetHeight);
                const D3D12_RANGE writeRange {0u, 0u};
                readSlot.mRightReadbackBuffer->Unmap(0u, &writeRange);
              }
            }
          } else {
            ConvertDownscaleRegionToBGRA8(
              static_cast<const uint8_t*>(mapped),
              readSlot.mSrcWidth,
              readSlot.mSrcHeight,
              readSlot.mRowPitch,
              readSlot.mFormat,
              readSlot.mCropRect,
              outBgra.data(),
              readSlot.mTargetWidth,
              0u,
              readSlot.mTargetWidth,
              readSlot.mTargetHeight);
          }
          const D3D12_RANGE writeRange {0u, 0u};
          readSlot.mReadbackBuffer->Unmap(0u, &writeRange);
          mLastProjBgra = outBgra;
          mLastProjWidth = readSlot.mTargetWidth;
          mLastProjHeight = readSlot.mTargetHeight;
          mLastProjTimestampMs = nowMs;
          readyBase = true;
        }
      } else {
        const bool canHoldProj =
          !mLastProjBgra.empty()
          && mLastProjWidth == readSlot.mTargetWidth
          && mLastProjHeight == readSlot.mTargetHeight
          && (readSlot.mRequestHadProjection
              || (nowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs);
        if (canHoldProj) {
          outBgra = mLastProjBgra;
          readyBase = true;
        } else if (readSlot.mOverlayQuadCount > 0u) {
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
        if (readSlot.mOverlayQuadCount > 0u && !mQuadCpuCache.empty()) {
          std::array<OpenXRMirror::MirrorViewCamera, 2> cameras {};
          const uint32_t camCount = OpenXRMirror::ComputeMirrorViewCameras(
            readSlot.mEyeMode,
            readSlot.mLeftPose,
            readSlot.mLeftFov,
            readSlot.mCropRect,
            readSlot.mHasProjection ? readSlot.mSrcWidth : readSlot.mTargetWidth,
            readSlot.mHasProjection ? readSlot.mSrcHeight : readSlot.mTargetHeight,
            readSlot.mRightPose,
            readSlot.mRightFov,
            readSlot.mRightCropRect,
            readSlot.mHasProjection
              ? (readSlot.mRightSameBuffer ? readSlot.mSrcWidth : readSlot.mRightSrcWidth)
              : readSlot.mTargetWidth,
            readSlot.mHasProjection
              ? (readSlot.mRightSameBuffer ? readSlot.mSrcHeight : readSlot.mRightSrcHeight)
              : readSlot.mTargetHeight,
            readSlot.mHasRightEye,
            readSlot.mTargetWidth,
            readSlot.mTargetHeight,
            cameras);

          compositeCachedQuads(
            outBgra,
            readSlot.mTargetWidth,
            readSlot.mTargetHeight,
            std::span<const OpenXRMirror::MirrorViewCamera>(cameras.data(), camCount),
            readSlot.mOverlayQuads.data(),
            readSlot.mOverlayQuadCount,
            readSlot.mOverlaySwapchainKey);
        }
        outWidth = readSlot.mTargetWidth;
        outHeight = readSlot.mTargetHeight;
        producedFrame = true;
      }
    }

    readSlot.mPending = false;
    mMirrorSlotHead = (mMirrorSlotHead + 1u) % static_cast<uint32_t>(mMirrorSlots.size());
  }

  // Step 2: Enqueue a new GPU readback for freshly-released swapchains at <= 60 Hz
  // (bypassing the 15ms throttle once when an uncached fresh UI quad is released),
  // or composite purely on CPU from mLastProjBgra + mQuadCpuCache when static.
  const bool needGpuWork = validProjRes || (quadSourceCount > 0u);
  const uint64_t mirrorMinIntervalMs =
    (nowMs < mMirrorBusyUntilMs) ? 33u : 16u;
  const bool throttled =
    (mLastMirrorSubmitMs != 0u && (nowMs - mLastMirrorSubmitMs) < mirrorMinIntervalMs);

  if (!needGpuWork) {
    if (!producedFrame && !throttled && request.mTargetWidth > 0u && request.mTargetHeight > 0u) {
      const bool canHoldProj =
        !mLastProjBgra.empty()
        && mLastProjWidth == request.mTargetWidth
        && mLastProjHeight == request.mTargetHeight
        && (request.mHasProjection
            || (nowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs);
      bool hasAnyCachedQuad = false;
      for (uint32_t qi = 0u; qi < quadCount; ++qi) {
        const uint64_t scKey = resolvedQuads[qi].mIsOwnOverlay
          ? ownOverlayKey
          : VRMirrorHandleToUInt64(resolvedQuads[qi].mSwapchain);
        const uint32_t arrayLayer =
          resolvedQuads[qi].mIsOwnOverlay ? 0u : resolvedQuads[qi].mArrayIndex;
        if (mQuadCpuCache.find(MakeQuadCacheKey(scKey, arrayLayer)) != mQuadCpuCache.end()) {
          hasAnyCachedQuad = true;
          break;
        }
      }
      if (canHoldProj || hasAnyCachedQuad) {
        const size_t outPixels =
          static_cast<size_t>(request.mTargetWidth) * request.mTargetHeight;
        if (canHoldProj) {
          outBgra = mLastProjBgra;
        } else {
          outBgra.resize(outPixels * 4u);
          for (size_t i = 0u; i < outPixels; ++i) {
            outBgra[i * 4u + 0u] = 20u;
            outBgra[i * 4u + 1u] = 13u;
            outBgra[i * 4u + 2u] = 10u;
            outBgra[i * 4u + 3u] = 255u;
          }
        }
        if (quadCount > 0u && hasAnyCachedQuad) {
          const XrRect2Di fullRect {
            {0, 0},
            {static_cast<int32_t>(request.mTargetWidth),
             static_cast<int32_t>(request.mTargetHeight)}};
          std::array<OpenXRMirror::MirrorViewCamera, 2> cameras {};
          const uint32_t camCount = OpenXRMirror::ComputeMirrorViewCameras(
            request.mEyeMode,
            request.mLeftPose,
            request.mLeftFov,
            fullRect,
            request.mTargetWidth,
            request.mTargetHeight,
            request.mRightPose,
            request.mRightFov,
            fullRect,
            request.mTargetWidth,
            request.mTargetHeight,
            request.mHasRightEye,
            request.mTargetWidth,
            request.mTargetHeight,
            cameras);
          compositeCachedQuads(
            outBgra,
            request.mTargetWidth,
            request.mTargetHeight,
            std::span<const OpenXRMirror::MirrorViewCamera>(cameras.data(), camCount),
            resolvedQuads.data(),
            quadCount,
            ownOverlayKey);
        }
        outWidth = request.mTargetWidth;
        outHeight = request.mTargetHeight;
        mLastMirrorSubmitMs = nowMs;
        producedFrame = true;
      }
    }
    return producedFrame;
  }

  if (throttled && !hasUncachedFreshUi) {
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

  const auto ensureReadbackBuf = [&](winrt::com_ptr<ID3D12Resource>& buf,
                                     uint64_t& curBytes,
                                     const uint64_t bytes) -> bool {
    if (bytes == 0u) {
      return true;
    }
    if (buf && curBytes >= bytes) {
      return true;
    }
    buf = nullptr;
    D3D12_HEAP_PROPERTIES heapProps {};
    heapProps.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufDesc {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = bytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(mDevice->CreateCommittedResource(
          &heapProps,
          D3D12_HEAP_FLAG_NONE,
          &bufDesc,
          D3D12_RESOURCE_STATE_COPY_DEST,
          nullptr,
          IID_PPV_ARGS(buf.put())))) {
      curBytes = 0u;
      return false;
    }
    curBytes = bytes;
    return true;
  };

  auto& writeSlot = mMirrorSlots[freeIdx];
  const uint64_t primaryAllocBytes = validProjRes ? totalBytes : 4096u;
  if (
    this->EnsureMirrorReadbackSlot(writeSlot, primaryAllocBytes)
    && (!validBoth || rightSameBuffer
        || ensureReadbackBuf(
          writeSlot.mRightReadbackBuffer,
          writeSlot.mRightBufferBytes,
          rightTotalBytes))) {
    for (uint32_t ti = 0u; ti < OpenXRMirror::kMaxQuadTextures; ++ti) {
      writeSlot.mQuadTextures[ti].mValid = false;
    }
    for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
      auto& qe = writeSlot.mQuadTextures[ti];
      if (ensureReadbackBuf(qe.mBuffer, qe.mBufferBytes, quadSources[ti].mTotalBytes)) {
        qe.mCacheKey = quadSources[ti].mCacheKey;
        qe.mSwapchainKey = quadSources[ti].mSwapchainKey;
        qe.mArrayLayer = quadSources[ti].mArrayLayer;
        qe.mReleaseGeneration = quadSources[ti].mReleaseGeneration;
        qe.mWidth = static_cast<uint32_t>(quadSources[ti].mDesc.Width);
        qe.mHeight = quadSources[ti].mDesc.Height;
        qe.mRowPitch = quadSources[ti].mFootprint.Footprint.RowPitch;
        qe.mPixelFormat = quadSources[ti].mPixelFormat;
        qe.mValid = true;
      }
    }

    if (
      SUCCEEDED(writeSlot.mAllocator->Reset())
      && SUCCEEDED(mMirrorCmdList->Reset(writeSlot.mAllocator.get(), nullptr))) {
      std::array<D3D12_RESOURCE_BARRIER, 2 + OpenXRMirror::kMaxQuadTextures> toCopy {};
      UINT barrierCount = 0u;
      if (validProjRes) {
        toCopy[barrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[barrierCount].Transition.pResource = primaryRes;
        toCopy[barrierCount].Transition.Subresource = subresource;
        toCopy[barrierCount].Transition.StateBefore = primaryState;
        toCopy[barrierCount].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ++barrierCount;
      }
      if (validBoth && !rightSameBuffer) {
        toCopy[barrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[barrierCount].Transition.pResource = rightRes.get();
        toCopy[barrierCount].Transition.Subresource = rightSubresource;
        toCopy[barrierCount].Transition.StateBefore = rightState;
        toCopy[barrierCount].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ++barrierCount;
      }
      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (!writeSlot.mQuadTextures[ti].mValid || quadSources[ti].mSharesEyeBarrier) {
          continue;
        }
        toCopy[barrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[barrierCount].Transition.pResource = quadSources[ti].mRes.get();
        toCopy[barrierCount].Transition.Subresource = quadSources[ti].mSubresource;
        toCopy[barrierCount].Transition.StateBefore = quadSources[ti].mState;
        toCopy[barrierCount].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ++barrierCount;
      }
      if (barrierCount > 0u) {
        mMirrorCmdList->ResourceBarrier(barrierCount, toCopy.data());
      }

      if (validProjRes) {
        D3D12_TEXTURE_COPY_LOCATION srcLoc {};
        srcLoc.pResource = primaryRes;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION dstLoc {};
        dstLoc.pResource = writeSlot.mReadbackBuffer.get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = footprint;
        mMirrorCmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
      }

      if (validBoth && !rightSameBuffer) {
        D3D12_TEXTURE_COPY_LOCATION srcR {};
        srcR.pResource = rightRes.get();
        srcR.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcR.SubresourceIndex = rightSubresource;
        D3D12_TEXTURE_COPY_LOCATION dstR {};
        dstR.pResource = writeSlot.mRightReadbackBuffer.get();
        dstR.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstR.PlacedFootprint = rightFootprint;
        mMirrorCmdList->CopyTextureRegion(&dstR, 0u, 0u, 0u, &srcR, nullptr);
      }

      for (uint32_t ti = 0u; ti < quadSourceCount; ++ti) {
        if (!writeSlot.mQuadTextures[ti].mValid) {
          continue;
        }
        D3D12_TEXTURE_COPY_LOCATION srcQ {};
        srcQ.pResource = quadSources[ti].mRes.get();
        srcQ.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcQ.SubresourceIndex = quadSources[ti].mSubresource;
        D3D12_TEXTURE_COPY_LOCATION dstQ {};
        dstQ.pResource = writeSlot.mQuadTextures[ti].mBuffer.get();
        dstQ.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstQ.PlacedFootprint = quadSources[ti].mFootprint;
        mMirrorCmdList->CopyTextureRegion(&dstQ, 0u, 0u, 0u, &srcQ, nullptr);
      }

      if (barrierCount > 0u) {
        for (UINT i = 0u; i < barrierCount; ++i) {
          std::swap(
            toCopy[i].Transition.StateBefore, toCopy[i].Transition.StateAfter);
        }
        mMirrorCmdList->ResourceBarrier(barrierCount, toCopy.data());
      }

      if (SUCCEEDED(mMirrorCmdList->Close())) {
        ID3D12CommandList* lists[] {mMirrorCmdList.get()};
        mCommandQueue->ExecuteCommandLists(1u, lists);
        writeSlot.mFenceValue = ++mMirrorFenceCounter;
        mCommandQueue->Signal(mMirrorFence.get(), writeSlot.mFenceValue);
        writeSlot.mHasProjection = validProjRes;
        writeSlot.mRequestHadProjection = request.mHasProjection;
        writeSlot.mOverlaySwapchainKey = ownOverlayKey;
        if (validProjRes) {
          writeSlot.mSrcWidth = static_cast<uint32_t>(resDesc.Width);
          writeSlot.mSrcHeight = resDesc.Height;
          writeSlot.mRowPitch = footprint.Footprint.RowPitch;
          writeSlot.mFormat =
            (primaryFmt != DXGI_FORMAT_UNKNOWN) ? primaryFmt : resDesc.Format;
          writeSlot.mCropRect = primaryRect;
          writeSlot.mRightSameBuffer = !validBoth || rightSameBuffer;
          writeSlot.mHasRightEye = validBoth && request.mHasRightEye;
          writeSlot.mRightCropRect = request.mRightRect;
          if (validBoth && !rightSameBuffer) {
            writeSlot.mRightSrcWidth = static_cast<uint32_t>(rightDesc.Width);
            writeSlot.mRightSrcHeight = rightDesc.Height;
            writeSlot.mRightRowPitch = rightFootprint.Footprint.RowPitch;
            writeSlot.mRightFormat =
              (rightFmt != DXGI_FORMAT_UNKNOWN) ? rightFmt : rightDesc.Format;
          } else {
            writeSlot.mRightSrcWidth = writeSlot.mSrcWidth;
            writeSlot.mRightSrcHeight = writeSlot.mSrcHeight;
          }
        } else {
          writeSlot.mSrcWidth = request.mTargetWidth;
          writeSlot.mSrcHeight = request.mTargetHeight;
          writeSlot.mRightSrcWidth = request.mTargetWidth;
          writeSlot.mRightSrcHeight = request.mTargetHeight;
          writeSlot.mRightSameBuffer = true;
          writeSlot.mHasRightEye = false;
          writeSlot.mCropRect = {{0, 0}, {static_cast<int32_t>(request.mTargetWidth), static_cast<int32_t>(request.mTargetHeight)}};
          writeSlot.mRightCropRect = writeSlot.mCropRect;
        }
        writeSlot.mQuadTextureCount = quadSourceCount;
        writeSlot.mOverlayQuadCount = quadCount;
        writeSlot.mOverlayQuads = resolvedQuads;
        writeSlot.mLeftFov = request.mLeftFov;
        writeSlot.mRightFov = request.mRightFov;
        writeSlot.mLeftPose = request.mLeftPose;
        writeSlot.mRightPose = request.mRightPose;
        writeSlot.mLeftOrientation = request.mLeftOrientation;
        writeSlot.mRightOrientation = request.mRightOrientation;
        writeSlot.mEyeMode = request.mEyeMode;
        writeSlot.mTargetWidth = request.mTargetWidth;
        writeSlot.mTargetHeight = request.mTargetHeight;
        writeSlot.mPending = true;
        mLastMirrorSubmitMs = nowMs;
      }
    }
  }

  return producedFrame;
}
SHM::Reader& OpenXRD3D12Kneeboard::GetSHM() { return *mSHM; }

}// namespace VDXROVR
