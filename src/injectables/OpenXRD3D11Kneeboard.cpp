// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.

#include "OpenXRD3D11Kneeboard.hpp"

#include "OpenXRNext.hpp"

#include <VDXROVR/D3D11.hpp>

#include <VDXROVR/config.hpp>
#include <VDXROVR/dprint.hpp>
#include <VDXROVR/scope_exit.hpp>
#include <VDXROVR/tracing.hpp>

#include <shims/winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <d3d11.h>

#include <DirectXColors.h>
#include <DirectXMath.h>
#include <directxtk/Effects.h>
#include <directxtk/PrimitiveBatch.h>
#include <directxtk/SpriteBatch.h>
#include <directxtk/VertexTypes.h>

#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr_platform.h>

using namespace DirectX::SimpleMath;

namespace VDXROVR {

OpenXRD3D11Kneeboard::OpenXRD3D11Kneeboard(
  XrInstance instance,
  XrSystemId systemID,
  XrSession session,
  OpenXRRuntimeID runtimeID,
  const std::shared_ptr<OpenXRNext>& next,
  const XrGraphicsBindingD3D11KHR& binding)
  : OpenXRKneeboard(instance, systemID, session, runtimeID, next) {
  dprint("{}", __FUNCTION__);
  VDXROVR_TraceLoggingScope("OpenXRD3D11Kneeboard()");

  mDevice.copy_from(binding.device);
  winrt::com_ptr<ID3D11DeviceContext> ctx;
  mDevice->GetImmediateContext(ctx.put());
  mImmediateContext = ctx.as<ID3D11DeviceContext1>();

  mRenderer = std::make_unique<D3D11::Renderer>(mDevice.get());

  mSHM = std::make_unique<SHM::D3D11::Reader>(
    SHM::ConsumerKind::OpenXR_D3D11, mDevice.get());
}

OpenXRD3D11Kneeboard::~OpenXRD3D11Kneeboard() {
  VDXROVR_TraceLoggingScope("~OpenXRD3D11Kneeboard()");
  this->OnMirrorConsumerInactive();
}

OpenXRD3D11Kneeboard::DXGIFormats OpenXRD3D11Kneeboard::GetDXGIFormats(
  OpenXRNext* oxr,
  XrSession session) {
  uint32_t formatCount {0};
  if (XR_FAILED(
        oxr->xrEnumerateSwapchainFormats(session, 0, &formatCount, nullptr))) {
    dprint("Failed to get swapchain format count");
    return {};
  }
  std::vector<int64_t> formats;
  formats.resize(formatCount);
  if (
    XR_FAILED(oxr->xrEnumerateSwapchainFormats(
      session, formatCount, &formatCount, formats.data()))
    || formatCount == 0) {
    dprint("Failed to enumerate swapchain formats");
    return {};
  }
  for (const auto it: formats) {
    dprint("Runtime supports swapchain format: {}", it);
  }
  // If this changes, we probably want to change the preference list below
  static_assert(SHM::SHARED_TEXTURE_PIXEL_FORMAT == DXGI_FORMAT_B8G8R8A8_UNORM);
  std::vector<DXGIFormats> preferredFormats {
    {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM},
    {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM},
  };
  for (const auto preferred: preferredFormats) {
    auto it = std::ranges::find(formats, preferred.mTextureFormat);
    if (it != formats.end()) {
      return preferred;
    }
  }

  auto format = static_cast<DXGI_FORMAT>(formats.front());
  return {format, format};
}

XrSwapchain OpenXRD3D11Kneeboard::CreateSwapchain(
  XrSession session,
  const PixelSize& size) {
  dprint("{}", __FUNCTION__);
  VDXROVR_TraceLoggingScope("OpenXRD3D11Kneeboard::CreateSwapchain()");

  auto oxr = this->GetOpenXR();

  auto formats = GetDXGIFormats(oxr, session);
  dprint(
    "Creating swapchain with format {}",
    static_cast<int>(formats.mTextureFormat));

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
  if (XR_FAILED(nextResult)) {
    dprint("Failed to create swapchain: {}", nextResult);
    return nullptr;
  }

  uint32_t imageCount = 0;
  nextResult =
    oxr->xrEnumerateSwapchainImages(swapchain, 0, &imageCount, nullptr);
  if (imageCount == 0 || XR_FAILED(nextResult)) {
    dprint("No images in swapchain: {}", nextResult);
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  dprint("{} images in swapchain", imageCount);

  std::vector<XrSwapchainImageD3D11KHR> images;
  images.resize(
    imageCount,
    XrSwapchainImageD3D11KHR {
      .type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR,
    });
  nextResult = oxr->xrEnumerateSwapchainImages(
    swapchain,
    imageCount,
    &imageCount,
    reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
  if (XR_FAILED(nextResult)) {
    dprint("Failed to enumerate images in swapchain: {}", nextResult);
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  if (images.at(0).type != XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) {
    dprint("Swap chain is not a D3D11 swapchain");
    VDXROVR_BREAK;
    oxr->xrDestroySwapchain(swapchain);
    return nullptr;
  }

  std::vector<SwapchainBufferResources> buffers;
  buffers.reserve(imageCount);
  for (size_t i = 0; i < imageCount; ++i) {
    auto& image = images.at(i);
#ifdef DEBUG
    if (image.type != XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR) {
      VDXROVR_BREAK;
    }
#endif
    buffers.push_back(
      {mDevice.get(), image.texture, formats.mRenderTargetViewFormat});
  }

  mSwapchainResources[swapchain] = {
    .mDimensions = size,
    .mBufferResources = std::move(buffers),
  };
  {
    std::vector<winrt::com_ptr<ID3D11Texture2D>> overlayImgs;
    overlayImgs.reserve(imageCount);
    for (const auto& img : images) {
      winrt::com_ptr<ID3D11Texture2D> ptr;
      ptr.copy_from(img.texture);
      overlayImgs.push_back(std::move(ptr));
    }
    std::scoped_lock lock(mAppSwapchainsMutex);
    mOverlaySwapchainImages[VRMirrorHandleToUInt64(swapchain)] =
      std::move(overlayImgs);
  }

  return swapchain;
}

void OpenXRD3D11Kneeboard::ReleaseSwapchainResources(XrSwapchain swapchain) {
  if (mImmediateContext) {
    mImmediateContext->Flush();
  }
  if (mSwapchainResources.contains(swapchain)) {
    mSwapchainResources.erase(swapchain);
  }
  std::scoped_lock lock(mAppSwapchainsMutex);
  mOverlaySwapchainImages.erase(VRMirrorHandleToUInt64(swapchain));
}

void OpenXRD3D11Kneeboard::RenderLayers(
  XrSwapchain swapchain,
  uint32_t swapchainTextureIndex,
  SHM::Frame frame,
  const std::span<SHM::LayerSprite>& layers) {
  VDXROVR_TraceLoggingScope("OpenXRD3D11Kneeboard::RenderLayers()");

  const auto srIt = mSwapchainResources.find(swapchain);
  if (srIt == mSwapchainResources.end()) [[unlikely]] {
    return;
  }
  D3D11::ScopedDeviceContextStateChange savedState(
    mImmediateContext, &mRenderState);

  mRenderer->RenderLayers(
    srIt->second,
    swapchainTextureIndex,
    mSHM->Map(std::move(frame)),
    layers,
    RenderMode::ClearAndRender);
}

namespace {

bool IsTypelessDXGIFormat(const DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return true;
    default:
      return false;
  }
}

DXGI_FORMAT MakeTypelessDXGIFormat(const DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
      return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
      return fmt;
  }
}

DXGI_FORMAT MakeMirrorSRVFormat(const DXGI_FORMAT fmt) noexcept {
  switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8X8_UNORM;
    default:
      return fmt;
  }
}

RECT ComputeAspectCroppedSrcRect(
  const XrRect2Di& rect,
  const uint32_t texW,
  const uint32_t texH,
  const float targetAspect) noexcept {
  const int32_t rx = std::clamp(rect.offset.x, 0, static_cast<int32_t>(texW));
  const int32_t ry = std::clamp(rect.offset.y, 0, static_cast<int32_t>(texH));
  const int32_t rw = (rect.extent.width > 0)
    ? std::clamp(rect.extent.width, 1, static_cast<int32_t>(texW) - rx)
    : static_cast<int32_t>(texW) - rx;
  const int32_t rh = (rect.extent.height > 0)
    ? std::clamp(rect.extent.height, 1, static_cast<int32_t>(texH) - ry)
    : static_cast<int32_t>(texH) - ry;

  if (rw <= 0 || rh <= 0 || targetAspect <= 0.01f) {
    return RECT {0, 0, static_cast<LONG>(texW), static_cast<LONG>(texH)};
  }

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
  return RECT {
    static_cast<LONG>(cropX),
    static_cast<LONG>(cropY),
    static_cast<LONG>(cropX + cropW),
    static_cast<LONG>(cropY + cropH),
  };
}

}// namespace

void OpenXRD3D11Kneeboard::OnAppSwapchainCreated(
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
  // consumer is actively connected so we never interfere with VDXR or hold
  // swapchain texture COM references while idle.
  TrackedAppSwapchain tracked {};
  tracked.mSwapchain = swapchain;
  tracked.mWidth = createInfo.width;
  tracked.mHeight = createInfo.height;
  tracked.mArraySize = (std::max)(1u, createInfo.arraySize);
  tracked.mSampleCount = (std::max)(1u, createInfo.sampleCount);
  tracked.mFormat = static_cast<DXGI_FORMAT>(createInfo.format);

  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains[VRMirrorHandleToUInt64(swapchain)] = std::move(tracked);
}

void OpenXRD3D11Kneeboard::OnAppSwapchainDestroyed(const XrSwapchain swapchain) {
  std::scoped_lock lock(mAppSwapchainsMutex);
  mAppSwapchains.erase(VRMirrorHandleToUInt64(swapchain));
}

void OpenXRD3D11Kneeboard::OnAppSwapchainImageAcquired(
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

void OpenXRD3D11Kneeboard::OnAppSwapchainImageReleased(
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
    }
  }
}

void OpenXRD3D11Kneeboard::EnsureSwapchainImagesEnumerated(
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
  std::vector<XrSwapchainImageD3D11KHR> images(
    imageCount,
    XrSwapchainImageD3D11KHR {.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
  if (XR_FAILED(oxr->xrEnumerateSwapchainImages(
        swapchain,
        imageCount,
        &imageCount,
        reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
    return;
  }

  std::vector<winrt::com_ptr<ID3D11Texture2D>> comImages;
  comImages.reserve(imageCount);
  D3D11_TEXTURE2D_DESC firstDesc {};
  bool hasFirstDesc = false;
  for (const auto& img : images) {
    winrt::com_ptr<ID3D11Texture2D> ptr;
    ptr.copy_from(img.texture);
    if (ptr && !hasFirstDesc) {
      ptr->GetDesc(&firstDesc);
      hasFirstDesc = true;
    }
    comImages.push_back(std::move(ptr));
  }

  std::scoped_lock lock(mAppSwapchainsMutex);
  auto& entry = mAppSwapchains[key];
  entry.mSwapchain = swapchain;
  if (hasFirstDesc) {
    if (entry.mWidth == 0u) {
      entry.mWidth = firstDesc.Width;
    }
    if (entry.mHeight == 0u) {
      entry.mHeight = firstDesc.Height;
    }
    if (entry.mFormat == DXGI_FORMAT_UNKNOWN) {
      entry.mFormat = firstDesc.Format;
    }
    entry.mArraySize = (std::max)(1u, firstDesc.ArraySize);
    entry.mSampleCount = (std::max)(1u, firstDesc.SampleDesc.Count);
  }
  entry.mImages = std::move(comImages);
  entry.mEnumerated = true;
}

void OpenXRD3D11Kneeboard::OnMirrorConsumerInactive() {
  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    for (auto& [_, sc] : mAppSwapchains) {
      sc.mImages.clear();
      sc.mEnumerated = false;
    }
  }
  mMirrorRtTexture = nullptr;
  mMirrorRtView = nullptr;
  for (auto& slot : mMirrorStaging) {
    slot = {};
  }
  mMirrorStagingHead = 0u;
  mLastMirrorSubmitMs = 0u;
  mMirrorRtWidth = 0u;
  mMirrorRtHeight = 0u;
  for (auto& entry : mMirrorScratchPool) {
    entry = {};
  }
  mMirrorScratchTick = 0u;
  mMirrorFrameId = 0u;
  mMirrorBusyUntilMs = 0u;
  mLastProjRtTexture = nullptr;
  mLastProjTimestampMs = 0u;
  mMirrorOverlayInputLayout = nullptr;
  mMirrorOverlayBatch.reset();
  mMirrorOverlayEffect.reset();
  mMirrorBlendFactorState = nullptr;
  mMirrorScissorRasterizerState = nullptr;
  mMirrorSpriteBatch.reset();
  mMirrorStates.reset();
}

bool OpenXRD3D11Kneeboard::EnsureMirrorResources(
  const uint32_t width,
  const uint32_t height) noexcept {
  if (
    mMirrorRtTexture && mMirrorRtView && mMirrorStaging[0].mTexture
    && mMirrorStaging[1].mTexture && mMirrorStaging[2].mTexture
    && mMirrorRtWidth == width && mMirrorRtHeight == height) {
    return true;
  }

  mMirrorRtTexture = nullptr;
  mMirrorRtView = nullptr;
  mLastProjRtTexture = nullptr;
  mLastProjTimestampMs = 0u;
  for (auto& slot : mMirrorStaging) {
    slot = {};
  }
  mMirrorStagingHead = 0u;
  mMirrorRtWidth = width;
  mMirrorRtHeight = height;

  D3D11_TEXTURE2D_DESC rtDesc {};
  rtDesc.Width = width;
  rtDesc.Height = height;
  rtDesc.MipLevels = 1u;
  rtDesc.ArraySize = 1u;
  rtDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  rtDesc.SampleDesc = {1u, 0u};
  rtDesc.Usage = D3D11_USAGE_DEFAULT;
  rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

  if (FAILED(mDevice->CreateTexture2D(&rtDesc, nullptr, mMirrorRtTexture.put()))) {
    return false;
  }
  if (FAILED(mDevice->CreateRenderTargetView(
        mMirrorRtTexture.get(), nullptr, mMirrorRtView.put()))) {
    return false;
  }

  D3D11_TEXTURE2D_DESC stgDesc = rtDesc;
  stgDesc.Usage = D3D11_USAGE_STAGING;
  stgDesc.BindFlags = 0u;
  stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  for (auto& slot : mMirrorStaging) {
    if (FAILED(mDevice->CreateTexture2D(&stgDesc, nullptr, slot.mTexture.put()))) {
      return false;
    }
    slot.mWidth = width;
    slot.mHeight = height;
    slot.mPending = false;
  }

  if (!mMirrorSpriteBatch) {
    mMirrorSpriteBatch = std::make_unique<DirectX::SpriteBatch>(
      mImmediateContext.get());
  }
  if (!mMirrorStates) {
    mMirrorStates = std::make_unique<DirectX::CommonStates>(mDevice.get());
  }
  if (!mMirrorOverlayEffect) {
    mMirrorOverlayEffect = std::make_unique<DirectX::BasicEffect>(mDevice.get());
    mMirrorOverlayEffect->SetTextureEnabled(true);
    mMirrorOverlayEffect->SetVertexColorEnabled(false);
    mMirrorOverlayEffect->SetLightingEnabled(false);
    mMirrorOverlayEffect->SetDiffuseColor(DirectX::Colors::White);
  }
  if (!mMirrorOverlayInputLayout && mMirrorOverlayEffect) {
    const void* shaderByteCode = nullptr;
    size_t byteCodeLength = 0;
    mMirrorOverlayEffect->GetVertexShaderBytecode(&shaderByteCode, &byteCodeLength);
    if (shaderByteCode && byteCodeLength > 0) {
      winrt::com_ptr<ID3D11InputLayout> layout;
      if (SUCCEEDED(mDevice->CreateInputLayout(
            DirectX::VertexPositionTexture::InputElements,
            DirectX::VertexPositionTexture::InputElementCount,
            shaderByteCode,
            byteCodeLength,
            layout.put()))) {
        mMirrorOverlayInputLayout = std::move(layout);
      }
    }
  }
  if (!mMirrorOverlayBatch) {
    mMirrorOverlayBatch =
      std::make_unique<DirectX::PrimitiveBatch<DirectX::VertexPositionTexture>>(
        mImmediateContext.get());
  }
  if (!mMirrorBlendFactorState) {
    D3D11_BLEND_DESC blendDesc {};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(mDevice->CreateBlendState(&blendDesc, mMirrorBlendFactorState.put()))) {
      return false;
    }
  }
  if (!mMirrorScissorRasterizerState) {
    D3D11_RASTERIZER_DESC rsDesc {};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    rsDesc.ScissorEnable = TRUE;
    if (FAILED(mDevice->CreateRasterizerState(
          &rsDesc, mMirrorScissorRasterizerState.put()))) {
      return false;
    }
  }
  return true;
}

ID3D11ShaderResourceView* OpenXRD3D11Kneeboard::PrepareSourceSRV(
  ID3D11Texture2D* srcTex,
  const uint32_t arrayIndex,
  const DXGI_FORMAT declaredFormat) noexcept {
  if (!srcTex) {
    return nullptr;
  }
  D3D11_TEXTURE2D_DESC srcDesc {};
  srcTex->GetDesc(&srcDesc);
  if (srcDesc.Width == 0u || srcDesc.Height == 0u) {
    return nullptr;
  }

  const DXGI_FORMAT srcTexFmt = srcDesc.Format;
  const DXGI_FORMAT scratchTexFmt = MakeTypelessDXGIFormat(srcTexFmt);
  DXGI_FORMAT effectiveFmt = srcTexFmt;
  if (
    IsTypelessDXGIFormat(srcTexFmt) && declaredFormat != DXGI_FORMAT_UNKNOWN
    && MakeTypelessDXGIFormat(declaredFormat) == scratchTexFmt) {
    effectiveFmt = declaredFormat;
  } else if (effectiveFmt == DXGI_FORMAT_UNKNOWN) {
    effectiveFmt = declaredFormat;
  }
  const DXGI_FORMAT srvFmt = MakeMirrorSRVFormat(effectiveFmt);
  const uint32_t clampedSlice =
    (std::min)(arrayIndex, srcDesc.ArraySize > 0u ? (srcDesc.ArraySize - 1u) : 0u);

  // Per-frame deduplication: if this exact source texture/slice was already copied
  // during this mirror frame (e.g. a 12-segment cylinder UI layer or stereo pass),
  // reuse its SRV immediately without issuing another full-texture VRAM copy.
  if (mMirrorFrameId != 0u) {
    for (auto& entry : mMirrorScratchPool) {
      if (
        entry.mTexture && entry.mSrv && entry.mSourceTex == srcTex
        && entry.mSourceSlice == clampedSlice && entry.mSrvFmt == srvFmt
        && entry.mCopiedFrameId == mMirrorFrameId) {
        entry.mLastUsedTick = ++mMirrorScratchTick;
        return entry.mSrv.get();
      }
    }
  }

  // Unbind PS SRV slot 0 before copying/resolving into any pooled scratch texture
  // so D3D11 never hits a read-write hazard against a previously drawn layer.
  ID3D11ShaderResourceView* nullSrv = nullptr;
  mImmediateContext->PSSetShaderResources(0u, 1u, &nullSrv);

  // Prefer a matching-format entry from an earlier frame so we preserve other
  // layers already cached during this frame.
  MirrorScratchEntry* chosen = nullptr;
  for (auto& entry : mMirrorScratchPool) {
    if (
      entry.mTexture && entry.mSrv && entry.mWidth == srcDesc.Width
      && entry.mHeight == srcDesc.Height && entry.mTexFmt == scratchTexFmt
      && entry.mSrvFmt == srvFmt && entry.mCopiedFrameId != mMirrorFrameId) {
      chosen = &entry;
      break;
    }
  }
  if (!chosen) {
    for (auto& entry : mMirrorScratchPool) {
      if (!entry.mTexture) {
        chosen = &entry;
        break;
      }
    }
  }
  if (!chosen) {
    // Reuse a matching entry from the current frame if no free slot exists,
    // otherwise evict the least-recently-used slot.
    for (auto& entry : mMirrorScratchPool) {
      if (
        entry.mTexture && entry.mSrv && entry.mWidth == srcDesc.Width
        && entry.mHeight == srcDesc.Height && entry.mTexFmt == scratchTexFmt
        && entry.mSrvFmt == srvFmt) {
        if (!chosen || entry.mLastUsedTick < chosen->mLastUsedTick) {
          chosen = &entry;
        }
      }
    }
  }
  if (!chosen) {
    chosen = &mMirrorScratchPool[0];
    for (auto& entry : mMirrorScratchPool) {
      if (entry.mLastUsedTick < chosen->mLastUsedTick) {
        chosen = &entry;
      }
    }
  }

  if (
    !chosen->mTexture || !chosen->mSrv || chosen->mWidth != srcDesc.Width
    || chosen->mHeight != srcDesc.Height || chosen->mTexFmt != scratchTexFmt
    || chosen->mSrvFmt != srvFmt) {
    chosen->mSrv = nullptr;
    chosen->mTexture = nullptr;
    chosen->mSourceTex = nullptr;
    chosen->mCopiedFrameId = 0u;
    D3D11_TEXTURE2D_DESC scratchDesc {};
    scratchDesc.Width = srcDesc.Width;
    scratchDesc.Height = srcDesc.Height;
    scratchDesc.MipLevels = 1u;
    scratchDesc.ArraySize = 1u;
    scratchDesc.Format = scratchTexFmt;
    scratchDesc.SampleDesc = {1u, 0u};
    scratchDesc.Usage = D3D11_USAGE_DEFAULT;
    scratchDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(mDevice->CreateTexture2D(
          &scratchDesc, nullptr, chosen->mTexture.put()))) {
      return nullptr;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc {};
    srvDesc.Format = srvFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0u;
    srvDesc.Texture2D.MipLevels = 1u;
    if (FAILED(mDevice->CreateShaderResourceView(
          chosen->mTexture.get(), &srvDesc, chosen->mSrv.put()))) {
      chosen->mTexture = nullptr;
      return nullptr;
    }
    chosen->mWidth = srcDesc.Width;
    chosen->mHeight = srcDesc.Height;
    chosen->mTexFmt = scratchTexFmt;
    chosen->mSrvFmt = srvFmt;
  }
  chosen->mLastUsedTick = ++mMirrorScratchTick;
  chosen->mSourceTex = srcTex;
  chosen->mSourceSlice = clampedSlice;
  chosen->mCopiedFrameId = mMirrorFrameId;

  const uint32_t srcSubresource =
    D3D11CalcSubresource(0u, clampedSlice, srcDesc.MipLevels);

  if (srcDesc.SampleDesc.Count > 1u) {
    const DXGI_FORMAT resolveFmt =
      IsTypelessDXGIFormat(srcTexFmt) ? srvFmt : srcTexFmt;
    mImmediateContext->ResolveSubresource(
      chosen->mTexture.get(), 0u, srcTex, srcSubresource, resolveFmt);
  } else {
    mImmediateContext->CopySubresourceRegion(
      chosen->mTexture.get(), 0u, 0u, 0u, 0u, srcTex, srcSubresource, nullptr);
  }
  return chosen->mSrv.get();
}

bool OpenXRD3D11Kneeboard::CaptureMirrorFrame(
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

  if (!mDevice || !mImmediateContext || request.mTargetWidth == 0u || request.mTargetHeight == 0u) {
    return false;
  }
  const uint64_t earlyNowMs = GetTickCount64();
  const uint64_t earlyMinIntervalMs =
    (earlyNowMs < mMirrorBusyUntilMs) ? 33u : 16u;
  if (
    !mMirrorStaging[mMirrorStagingHead].mPending
    && mLastMirrorSubmitMs != 0u
    && (earlyNowMs - mLastMirrorSubmitMs) < earlyMinIntervalMs) {
    return false;
  }

  // Lazily enumerate active projection, secondary projection, and game UI quad
  // swapchains when a mirror consumer is attached (never inside xrCreateSwapchain).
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

  struct ResolvedQuadTex {
    winrt::com_ptr<ID3D11Texture2D> mTex;
    uint32_t mSlice {0};
    DXGI_FORMAT mFormat {DXGI_FORMAT_UNKNOWN};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
  };

  winrt::com_ptr<ID3D11Texture2D> leftTex;
  winrt::com_ptr<ID3D11Texture2D> rightTex;
  winrt::com_ptr<ID3D11Texture2D> ovlProjLeftTex;
  winrt::com_ptr<ID3D11Texture2D> ovlProjRightTex;
  winrt::com_ptr<ID3D11Texture2D> overlayTex;
  DXGI_FORMAT leftFmt = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT rightFmt = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT ovlProjLeftFmt = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT ovlProjRightFmt = DXGI_FORMAT_UNKNOWN;
  uint32_t leftW = 0u;
  uint32_t leftH = 0u;
  uint32_t rightW = 0u;
  uint32_t rightH = 0u;
  uint32_t ovlProjLeftW = 0u;
  uint32_t ovlProjLeftH = 0u;
  uint32_t ovlProjRightW = 0u;
  uint32_t ovlProjRightH = 0u;
  std::array<ResolvedQuadTex, OpenXRMirror::kMaxOverlayQuads> quadTextures {};

  {
    std::scoped_lock lock(mAppSwapchainsMutex);
    const auto lookupAppTex = [&](const XrSwapchain sc,
                                  winrt::com_ptr<ID3D11Texture2D>& outTex,
                                  DXGI_FORMAT& outFmt,
                                  uint32_t& outW,
                                  uint32_t& outH) {
      if (!static_cast<bool>(sc)) {
        return;
      }
      const auto it = mAppSwapchains.find(VRMirrorHandleToUInt64(sc));
      if (
        it != mAppSwapchains.end() && it->second.mHasReleased
        && !it->second.mImages.empty()) {
        const uint32_t idx = it->second.mLastReleasedIndex;
        if (idx < it->second.mImages.size()) {
          outTex = it->second.mImages[idx];
          outFmt = it->second.mFormat;
          outW = it->second.mWidth;
          outH = it->second.mHeight;
        }
      }
    };

    if (request.mHasProjection) {
      lookupAppTex(request.mLeftSwapchain, leftTex, leftFmt, leftW, leftH);
      lookupAppTex(request.mRightSwapchain, rightTex, rightFmt, rightW, rightH);
    }
    if (request.mHasOverlayProjection) {
      lookupAppTex(
        request.mOvlProjLeftSwapchain,
        ovlProjLeftTex,
        ovlProjLeftFmt,
        ovlProjLeftW,
        ovlProjLeftH);
      lookupAppTex(
        request.mOvlProjRightSwapchain,
        ovlProjRightTex,
        ovlProjRightFmt,
        ovlProjRightW,
        ovlProjRightH);
    }
    if (request.mHasOverlay && request.mShowOverlays) {
      const auto ovlIt = mOverlaySwapchainImages.find(
        VRMirrorHandleToUInt64(request.mOverlaySwapchain));
      if (
        ovlIt != mOverlaySwapchainImages.end()
        && request.mOverlayImageIndex < ovlIt->second.size()) {
        overlayTex = ovlIt->second[request.mOverlayImageIndex];
      }
    }
    for (uint32_t qi = 0u; qi < request.mOverlayQuadCount; ++qi) {
      const auto& quad = request.mOverlayQuads[qi];
      if (quad.mIsOwnOverlay) {
        if (overlayTex) {
          D3D11_TEXTURE2D_DESC desc {};
          overlayTex->GetDesc(&desc);
          quadTextures[qi] = {
            .mTex = overlayTex,
            .mSlice = 0u,
            .mFormat = DXGI_FORMAT_B8G8R8A8_UNORM,
            .mWidth = desc.Width,
            .mHeight = desc.Height,
          };
        }
      } else {
        auto& qt = quadTextures[qi];
        lookupAppTex(quad.mSwapchain, qt.mTex, qt.mFormat, qt.mWidth, qt.mHeight);
        qt.mSlice = quad.mArrayIndex;
        if (qt.mTex && (qt.mWidth == 0u || qt.mHeight == 0u)) {
          D3D11_TEXTURE2D_DESC desc {};
          qt.mTex->GetDesc(&desc);
          qt.mWidth = desc.Width;
          qt.mHeight = desc.Height;
        }
      }
    }
  }

  const bool hasProjTex = static_cast<bool>(leftTex) || static_cast<bool>(rightTex);
  const bool hasOvlProjTex =
    request.mHasOverlayProjection && (static_cast<bool>(ovlProjLeftTex) || static_cast<bool>(ovlProjRightTex));
  const bool canHoldLastProj =
    !hasProjTex && static_cast<bool>(mLastProjRtTexture)
    && mMirrorRtWidth == request.mTargetWidth
    && mMirrorRtHeight == request.mTargetHeight
    && (request.mHasProjection
        || (earlyNowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs);
  if (!hasProjTex && !canHoldLastProj && !hasOvlProjTex && request.mOverlayQuadCount == 0u) {
    return false;
  }
  if (hasProjTex) {
    if (!leftTex) {
      leftTex = rightTex;
      leftFmt = rightFmt;
      leftW = rightW;
      leftH = rightH;
    }
    if (!rightTex) {
      rightTex = leftTex;
      rightFmt = leftFmt;
      rightW = leftW;
      rightH = leftH;
    }
  } else {
    leftW = request.mTargetWidth;
    leftH = request.mTargetHeight;
    rightW = request.mTargetWidth;
    rightH = request.mTargetHeight;
  }

  if (!this->EnsureMirrorResources(request.mTargetWidth, request.mTargetHeight)) {
    return false;
  }

  outSourceWidth = leftW;
  outSourceHeight = leftH;

  // Step 1: Drain completed staging slots in strict FIFO order without
  // overwriting pending in-flight copies (prevents permanent DO_NOT_WAIT
  // starvation under VDXR's multi-frame GPU latency).
  bool producedFrame = false;
  for (uint32_t step = 0u; step < mMirrorStaging.size(); ++step) {
    auto& slot = mMirrorStaging[mMirrorStagingHead];
    if (!slot.mPending || !slot.mTexture) {
      break;
    }
    D3D11_MAPPED_SUBRESOURCE mapped {};
    const HRESULT mapHr = mImmediateContext->Map(
      slot.mTexture.get(),
      0u,
      D3D11_MAP_READ,
      D3D11_MAP_FLAG_DO_NOT_WAIT,
      &mapped);
    if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
      mMirrorBusyUntilMs = GetTickCount64() + 500u;
      break;
    }
    if (SUCCEEDED(mapHr) && mapped.pData) {
      const size_t rowBytes = static_cast<size_t>(slot.mWidth) * 4u;
      outBgra.resize(rowBytes * static_cast<size_t>(slot.mHeight));
      const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData);
      if (mapped.RowPitch == rowBytes) {
        std::memcpy(outBgra.data(), srcBytes, rowBytes * static_cast<size_t>(slot.mHeight));
      } else {
        for (uint32_t y = 0u; y < slot.mHeight; ++y) {
          std::memcpy(
            outBgra.data() + (static_cast<size_t>(y) * rowBytes),
            srcBytes + (static_cast<size_t>(y) * mapped.RowPitch),
            rowBytes);
        }
      }
      mImmediateContext->Unmap(slot.mTexture.get(), 0u);
      outWidth = slot.mWidth;
      outHeight = slot.mHeight;
      producedFrame = true;
    }
    slot.mPending = false;
    mMirrorStagingHead = (mMirrorStagingHead + 1u) % static_cast<uint32_t>(mMirrorStaging.size());
  }

  // Step 2: Enqueue a new GPU downscale/copy into a free staging slot at <= 60 Hz
  // (automatically backing off to 30 Hz for 500 ms under GPU backpressure).
  const uint64_t nowMs = GetTickCount64();
  const uint64_t minIntervalMs = (nowMs < mMirrorBusyUntilMs) ? 33u : 16u;
  if (mLastMirrorSubmitMs != 0u && (nowMs - mLastMirrorSubmitMs) < minIntervalMs) {
    return producedFrame;
  }

  uint32_t freeIdx = static_cast<uint32_t>(mMirrorStaging.size());
  for (uint32_t offset = 0u; offset < mMirrorStaging.size(); ++offset) {
    const uint32_t candidate =
      (mMirrorStagingHead + offset) % static_cast<uint32_t>(mMirrorStaging.size());
    if (!mMirrorStaging[candidate].mPending) {
      freeIdx = candidate;
      break;
    }
  }
  if (freeIdx >= mMirrorStaging.size()) {
    mMirrorBusyUntilMs = nowMs + 500u;
    return producedFrame;
  }
  ++mMirrorFrameId;

  const auto selectBlendState = [&](const OpenXRMirror::LayerBlendMode mode) noexcept
    -> ID3D11BlendState* {
    switch (mode) {
      case OpenXRMirror::LayerBlendMode::Opaque:
        return mMirrorStates->Opaque();
      case OpenXRMirror::LayerBlendMode::Unpremultiplied:
        return mMirrorStates->NonPremultiplied();
      case OpenXRMirror::LayerBlendMode::Premultiplied:
      default:
        return mMirrorStates->AlphaBlend();
    }
  };

  {
    D3D11::ScopedDeviceContextStateChange savedState(
      mImmediateContext, &mRenderState);

    ID3D11RenderTargetView* rtv = mMirrorRtView.get();
    mImmediateContext->OMSetRenderTargets(1u, &rtv, nullptr);
    const float clearColor[4] {0.039f, 0.051f, 0.078f, 1.0f};
    mImmediateContext->ClearRenderTargetView(rtv, clearColor);

    const D3D11_VIEWPORT vp {
      .TopLeftX = 0.0f,
      .TopLeftY = 0.0f,
      .Width = static_cast<float>(request.mTargetWidth),
      .Height = static_cast<float>(request.mTargetHeight),
      .MinDepth = 0.0f,
      .MaxDepth = 1.0f,
    };
    mImmediateContext->RSSetViewports(1u, &vp);
    mMirrorSpriteBatch->SetViewport(vp);

    const float fullAspect = static_cast<float>(request.mTargetWidth)
      / static_cast<float>(request.mTargetHeight);

    const auto makeEyeSrcRect = [](const XrRect2Di& rect,
                                   const uint32_t texW,
                                   const uint32_t texH) noexcept -> RECT {
      const int32_t rx = std::clamp(rect.offset.x, 0, static_cast<int32_t>(texW));
      const int32_t ry = std::clamp(rect.offset.y, 0, static_cast<int32_t>(texH));
      const int32_t rw = (rect.extent.width > 0)
        ? std::clamp(rect.extent.width, 1, static_cast<int32_t>(texW) - rx)
        : (std::max)(1, static_cast<int32_t>(texW) - rx);
      const int32_t rh = (rect.extent.height > 0)
        ? std::clamp(rect.extent.height, 1, static_cast<int32_t>(texH) - ry)
        : (std::max)(1, static_cast<int32_t>(texH) - ry);
      return RECT {rx, ry, rx + rw, ry + rh};
    };
    const auto toWinRect = [](const OpenXRMirror::BlendEyeRect& r) noexcept -> RECT {
      return RECT {r.mDstX0, r.mDstY0, r.mDstX1, r.mDstY1};
    };

    bool drewAny = false;
    if (hasProjTex) {
      if (IsVRMirrorBlendedEyeMode(request.mEyeMode) && request.mHasRightEye) {
        const bool rightDominant =
          (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
        const auto layout = OpenXRMirror::ComputeBlendLayout(
          request.mLeftFov,
          request.mRightFov,
          request.mLeftOrientation,
          request.mRightOrientation,
          request.mTargetWidth,
          request.mTargetHeight,
          rightDominant);

        const RECT srcL = makeEyeSrcRect(request.mLeftRect, leftW, leftH);
        const RECT srcR = makeEyeSrcRect(request.mRightRect, rightW, rightH);
        const RECT dstL = toWinRect(layout.mLeftDst);
        const RECT dstR = toWinRect(layout.mRightDst);

        ID3D11Texture2D* secTex = rightDominant ? leftTex.get() : rightTex.get();
        const uint32_t secSlice =
          rightDominant ? request.mLeftArrayIndex : request.mRightArrayIndex;
        const DXGI_FORMAT secFmt = rightDominant ? leftFmt : rightFmt;
        const RECT secSrc = rightDominant ? srcL : srcR;
        const RECT secDst = rightDominant ? dstL : dstR;

        ID3D11Texture2D* domTex = rightDominant ? rightTex.get() : leftTex.get();
        const uint32_t domSlice =
          rightDominant ? request.mRightArrayIndex : request.mLeftArrayIndex;
        const DXGI_FORMAT domFmt = rightDominant ? rightFmt : leftFmt;
        const RECT domSrc = rightDominant ? srcR : srcL;
        const RECT domDst = rightDominant ? dstR : dstL;

        const int32_t tgtW = static_cast<int32_t>(request.mTargetWidth);
        const int32_t tgtH = static_cast<int32_t>(request.mTargetHeight);
        const int32_t f0 = std::clamp(layout.mFeatherX0, 0, tgtW);
        const int32_t f1 = std::clamp(layout.mFeatherX1, f0, tgtW);
        const bool needSecondary = rightDominant ? (f1 > 0) : (f0 < tgtW);

        if (needSecondary) {
          if (auto* secSrv = this->PrepareSourceSRV(secTex, secSlice, secFmt)) {
            mMirrorSpriteBatch->Begin(
              DirectX::SpriteSortMode_Immediate,
              mMirrorStates->Opaque(),
              mMirrorStates->LinearClamp(),
              nullptr,
              mMirrorStates->CullNone());
            mMirrorSpriteBatch->Draw(secSrv, secDst, &secSrc);
            mMirrorSpriteBatch->End();
            drewAny = true;
          }
        }

        if (auto* domSrv = this->PrepareSourceSRV(domTex, domSlice, domFmt)) {
          const int32_t coreX0 = rightDominant ? f1 : 0;
          const int32_t coreX1 = rightDominant ? tgtW : f0;
          if (coreX1 > coreX0 && mMirrorScissorRasterizerState) {
            const D3D11_RECT coreScissor {coreX0, 0, coreX1, tgtH};
            mMirrorSpriteBatch->Begin(
              DirectX::SpriteSortMode_Immediate,
              mMirrorStates->Opaque(),
              mMirrorStates->LinearClamp(),
              nullptr,
              mMirrorScissorRasterizerState.get(),
              [this, coreScissor]() {
                mImmediateContext->RSSetScissorRects(1u, &coreScissor);
              });
            mMirrorSpriteBatch->Draw(domSrv, domDst, &domSrc);
            mMirrorSpriteBatch->End();
            drewAny = true;
          }

          const int32_t featherW = f1 - f0;
          if (featherW > 0 && mMirrorBlendFactorState && mMirrorScissorRasterizerState) {
            constexpr int32_t kFeatherSlices = 12;
            const int32_t sliceCount = (std::min)(kFeatherSlices, featherW);
            for (int32_t s = 0; s < sliceCount; ++s) {
              const int32_t sx0 = f0 + ((s * featherW) / sliceCount);
              const int32_t sx1 = f0 + (((s + 1) * featherW) / sliceCount);
              if (sx1 <= sx0) {
                continue;
              }
              const float t =
                (static_cast<float>(s) + 0.5f) / static_cast<float>(sliceCount);
              const float smooth = OpenXRMirror::Smoothstep01(t);
              const float domWeight = rightDominant ? smooth : (1.0f - smooth);
              const float factor[4] {domWeight, domWeight, domWeight, 1.0f};
              const D3D11_RECT sliceScissor {sx0, 0, sx1, tgtH};
              mMirrorSpriteBatch->Begin(
                DirectX::SpriteSortMode_Immediate,
                mMirrorBlendFactorState.get(),
                mMirrorStates->LinearClamp(),
                nullptr,
                mMirrorScissorRasterizerState.get(),
                [this, factor, sliceScissor]() {
                  mImmediateContext->OMSetBlendState(
                    mMirrorBlendFactorState.get(), factor, 0xFFFFFFFFu);
                  mImmediateContext->RSSetScissorRects(1u, &sliceScissor);
                });
              mMirrorSpriteBatch->Draw(domSrv, domDst, &domSrc);
              mMirrorSpriteBatch->End();
            }
            drewAny = true;
          }
        }
      } else if (request.mEyeMode == VRMirrorEyeMode::Both) {
        const uint32_t halfW = request.mTargetWidth / 2u;
        const float halfAspect =
          static_cast<float>(halfW) / static_cast<float>(request.mTargetHeight);

        if (auto* leftSrv = this->PrepareSourceSRV(
              leftTex.get(), request.mLeftArrayIndex, leftFmt)) {
          const RECT srcL = ComputeAspectCroppedSrcRect(
            request.mLeftRect, leftW, leftH, halfAspect);
          const RECT dstL {0, 0, static_cast<LONG>(halfW), static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate,
            mMirrorStates->Opaque(),
            mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(leftSrv, dstL, &srcL);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }

        if (auto* rightSrv = this->PrepareSourceSRV(
              rightTex.get(), request.mRightArrayIndex, rightFmt)) {
          const RECT srcR = ComputeAspectCroppedSrcRect(
            request.mRightRect, rightW, rightH, halfAspect);
          const RECT dstR {
            static_cast<LONG>(halfW),
            0,
            static_cast<LONG>(request.mTargetWidth),
            static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate,
            mMirrorStates->Opaque(),
            mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(rightSrv, dstR, &srcR);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
      } else {
        const bool useRight = (request.mEyeMode == VRMirrorEyeMode::Right);
        ID3D11Texture2D* eyeTex = useRight ? rightTex.get() : leftTex.get();
        const uint32_t eyeSlice =
          useRight ? request.mRightArrayIndex : request.mLeftArrayIndex;
        const DXGI_FORMAT eyeFmt = useRight ? rightFmt : leftFmt;
        const XrRect2Di eyeRect = useRight ? request.mRightRect : request.mLeftRect;
        const uint32_t eyeW = useRight ? rightW : leftW;
        const uint32_t eyeH = useRight ? rightH : leftH;

        if (auto* eyeSrv = this->PrepareSourceSRV(eyeTex, eyeSlice, eyeFmt)) {
          const RECT src = ComputeAspectCroppedSrcRect(eyeRect, eyeW, eyeH, fullAspect);
          const RECT dst {
            0,
            0,
            static_cast<LONG>(request.mTargetWidth),
            static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate,
            mMirrorStates->Opaque(),
            mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(eyeSrv, dst, &src);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
      }
      if (drewAny && mMirrorRtTexture) {
        if (!mLastProjRtTexture) {
          D3D11_TEXTURE2D_DESC holdDesc {};
          mMirrorRtTexture->GetDesc(&holdDesc);
          holdDesc.BindFlags = 0u;
          mDevice->CreateTexture2D(&holdDesc, nullptr, mLastProjRtTexture.put());
        }
        if (mLastProjRtTexture) {
          mImmediateContext->CopyResource(
            mLastProjRtTexture.get(), mMirrorRtTexture.get());
          mLastProjTimestampMs = nowMs;
        }
      }
    } else if (
      mLastProjRtTexture && mMirrorRtTexture
      && (request.mHasProjection
          || (nowMs - mLastProjTimestampMs) <= OpenXRMirror::kProjectionHoldGraceMs)) {
      mImmediateContext->CopyResource(
        mMirrorRtTexture.get(), mLastProjRtTexture.get());
      drewAny = true;
    }

    // Optional secondary game HUD projection layer (e.g. transparent VR HUD projection).
    if (request.mHasOverlayProjection && (ovlProjLeftTex || ovlProjRightTex)) {
      if (!ovlProjLeftTex) {
        ovlProjLeftTex = ovlProjRightTex;
        ovlProjLeftFmt = ovlProjRightFmt;
        ovlProjLeftW = ovlProjRightW;
        ovlProjLeftH = ovlProjRightH;
      }
      if (!ovlProjRightTex) {
        ovlProjRightTex = ovlProjLeftTex;
        ovlProjRightFmt = ovlProjLeftFmt;
        ovlProjRightW = ovlProjLeftW;
        ovlProjRightH = ovlProjLeftH;
      }
      ID3D11BlendState* const hudBlend = selectBlendState(request.mOvlProjBlendMode);
      if (IsVRMirrorBlendedEyeMode(request.mEyeMode)) {
        const bool rightDominant =
          (request.mEyeMode == VRMirrorEyeMode::BothRightDominant);
        const auto layout = OpenXRMirror::ComputeBlendLayout(
          request.mOvlProjLeftFov,
          request.mOvlProjRightFov,
          request.mOvlProjLeftOrientation,
          request.mOvlProjRightOrientation,
          request.mTargetWidth,
          request.mTargetHeight,
          rightDominant);
        ID3D11Texture2D* domTex = rightDominant ? ovlProjRightTex.get() : ovlProjLeftTex.get();
        const uint32_t domSlice =
          rightDominant ? request.mOvlProjRightArrayIndex : request.mOvlProjLeftArrayIndex;
        const DXGI_FORMAT domFmt = rightDominant ? ovlProjRightFmt : ovlProjLeftFmt;
        const RECT domSrc = rightDominant
          ? makeEyeSrcRect(request.mOvlProjRightRect, ovlProjRightW, ovlProjRightH)
          : makeEyeSrcRect(request.mOvlProjLeftRect, ovlProjLeftW, ovlProjLeftH);
        const RECT domDst = toWinRect(rightDominant ? layout.mRightDst : layout.mLeftDst);
        if (auto* domSrv = this->PrepareSourceSRV(domTex, domSlice, domFmt)) {
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate,
            hudBlend,
            mMirrorStates->LinearClamp(),
            nullptr,
            mMirrorStates->CullNone());
          mMirrorSpriteBatch->Draw(domSrv, domDst, &domSrc);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
      } else if (request.mEyeMode == VRMirrorEyeMode::Both) {
        const uint32_t halfW = request.mTargetWidth / 2u;
        const float halfAspect =
          static_cast<float>(halfW) / static_cast<float>(request.mTargetHeight);
        if (auto* lSrv = this->PrepareSourceSRV(
              ovlProjLeftTex.get(), request.mOvlProjLeftArrayIndex, ovlProjLeftFmt)) {
          const RECT srcL = ComputeAspectCroppedSrcRect(
            request.mOvlProjLeftRect, ovlProjLeftW, ovlProjLeftH, halfAspect);
          const RECT dstL {0, 0, static_cast<LONG>(halfW), static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate, hudBlend, mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(lSrv, dstL, &srcL);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
        if (auto* rSrv = this->PrepareSourceSRV(
              ovlProjRightTex.get(), request.mOvlProjRightArrayIndex, ovlProjRightFmt)) {
          const RECT srcR = ComputeAspectCroppedSrcRect(
            request.mOvlProjRightRect, ovlProjRightW, ovlProjRightH, halfAspect);
          const RECT dstR {
            static_cast<LONG>(halfW),
            0,
            static_cast<LONG>(request.mTargetWidth),
            static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate, hudBlend, mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(rSrv, dstR, &srcR);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
      } else {
        const bool useRight = (request.mEyeMode == VRMirrorEyeMode::Right);
        ID3D11Texture2D* eyeTex = useRight ? ovlProjRightTex.get() : ovlProjLeftTex.get();
        const uint32_t eyeSlice =
          useRight ? request.mOvlProjRightArrayIndex : request.mOvlProjLeftArrayIndex;
        const DXGI_FORMAT eyeFmt = useRight ? ovlProjRightFmt : ovlProjLeftFmt;
        const XrRect2Di eyeRect = useRight ? request.mOvlProjRightRect : request.mOvlProjLeftRect;
        const uint32_t eyeW = useRight ? ovlProjRightW : ovlProjLeftW;
        const uint32_t eyeH = useRight ? ovlProjRightH : ovlProjLeftH;
        if (auto* eyeSrv = this->PrepareSourceSRV(eyeTex, eyeSlice, eyeFmt)) {
          const RECT src = ComputeAspectCroppedSrcRect(eyeRect, eyeW, eyeH, fullAspect);
          const RECT dst {
            0,
            0,
            static_cast<LONG>(request.mTargetWidth),
            static_cast<LONG>(request.mTargetHeight)};
          mMirrorSpriteBatch->Begin(
            DirectX::SpriteSortMode_Immediate, hudBlend, mMirrorStates->LinearClamp());
          mMirrorSpriteBatch->Draw(eyeSrv, dst, &src);
          mMirrorSpriteBatch->End();
          drewAny = true;
        }
      }
    }

    // Native 3D VR composition quads & tessellated cylinders (game UI layers +
    // optional kneeboard overlays when enabled), rendered in OpenXR painter order.
    if (
      request.mOverlayQuadCount > 0u && mMirrorOverlayEffect
      && mMirrorOverlayBatch && mMirrorOverlayInputLayout) {
      std::array<OpenXRMirror::MirrorViewCamera, 2> cameras {};
      const uint32_t camCount = OpenXRMirror::ComputeMirrorViewCameras(
        request.mEyeMode,
        request.mLeftPose,
        request.mLeftFov,
        request.mLeftRect,
        leftW,
        leftH,
        request.mRightPose,
        request.mRightFov,
        request.mRightRect,
        rightW,
        rightH,
        request.mHasRightEye,
        request.mTargetWidth,
        request.mTargetHeight,
        cameras);

      constexpr float kNearZ = 0.02f;
      constexpr float kFarZ = 100.0f;
      ID3D11SamplerState* linearClamp = mMirrorStates->LinearClamp();
      mImmediateContext->OMSetDepthStencilState(mMirrorStates->DepthNone(), 0u);
      mImmediateContext->RSSetState(mMirrorStates->CullNone());
      mImmediateContext->PSSetSamplers(0u, 1u, &linearClamp);
      mImmediateContext->IASetInputLayout(mMirrorOverlayInputLayout.get());

      mMirrorOverlayEffect->SetWorld(DirectX::XMMatrixIdentity());
      mMirrorOverlayEffect->SetView(DirectX::XMMatrixIdentity());

      for (uint32_t ci = 0u; ci < camCount; ++ci) {
        const auto& cam = cameras[ci];
        const int32_t vpW = cam.mViewportX1 - cam.mViewportX0;
        const int32_t vpH = cam.mViewportY1 - cam.mViewportY0;
        if (vpW <= 0 || vpH <= 0) {
          continue;
        }
        const D3D11_VIEWPORT camVp {
          .TopLeftX = static_cast<float>(cam.mViewportX0),
          .TopLeftY = static_cast<float>(cam.mViewportY0),
          .Width = static_cast<float>(vpW),
          .Height = static_cast<float>(vpH),
          .MinDepth = 0.0f,
          .MaxDepth = 1.0f,
        };
        mImmediateContext->RSSetViewports(1u, &camVp);

        const auto projMat = DirectX::XMMatrixPerspectiveOffCenterRH(
          cam.mTanLeft * kNearZ,
          cam.mTanRight * kNearZ,
          cam.mTanBottom * kNearZ,
          cam.mTanTop * kNearZ,
          kNearZ,
          kFarZ);
        mMirrorOverlayEffect->SetProjection(projMat);

        // Batch consecutive quads sharing the same SRV and blend mode (such as all
        // 12 segments of a tessellated OpenXR cylinder UI layer) into a single
        // PrimitiveBatch Begin/End draw call while preserving exact painter order.
        ID3D11ShaderResourceView* activeSrv = nullptr;
        OpenXRMirror::LayerBlendMode activeBlend =
          OpenXRMirror::LayerBlendMode::Premultiplied;
        bool batchOpen = false;
        const auto flushBatch = [&]() noexcept {
          if (batchOpen) {
            mMirrorOverlayBatch->End();
            batchOpen = false;
          }
        };

        for (uint32_t qi = 0u; qi < request.mOverlayQuadCount; ++qi) {
          const auto& qt = quadTextures[qi];
          if (!qt.mTex || qt.mWidth == 0u || qt.mHeight == 0u) {
            continue;
          }
          std::array<OpenXRMirror::QuadCornerCam, 4> corners {};
          if (!OpenXRMirror::TransformQuadCornersToCameraSpace(
                request.mOverlayQuads[qi], cam, qt.mWidth, qt.mHeight, corners)) {
            continue;
          }
          auto* quadSrv = this->PrepareSourceSRV(qt.mTex.get(), qt.mSlice, qt.mFormat);
          if (!quadSrv) {
            continue;
          }
          const auto quadBlend = request.mOverlayQuads[qi].mBlendMode;
          if (!batchOpen || quadSrv != activeSrv || quadBlend != activeBlend) {
            flushBatch();
            mImmediateContext->OMSetBlendState(
              selectBlendState(quadBlend), nullptr, 0xFFFFFFFFu);
            mMirrorOverlayEffect->SetTexture(quadSrv);
            mMirrorOverlayEffect->Apply(mImmediateContext.get());
            mMirrorOverlayBatch->Begin();
            activeSrv = quadSrv;
            activeBlend = quadBlend;
            batchOpen = true;
          }
          const DirectX::VertexPositionTexture v0(
            DirectX::XMFLOAT3(corners[0].mX, corners[0].mY, corners[0].mZ),
            DirectX::XMFLOAT2(corners[0].mU, corners[0].mV));
          const DirectX::VertexPositionTexture v1(
            DirectX::XMFLOAT3(corners[1].mX, corners[1].mY, corners[1].mZ),
            DirectX::XMFLOAT2(corners[1].mU, corners[1].mV));
          const DirectX::VertexPositionTexture v2(
            DirectX::XMFLOAT3(corners[2].mX, corners[2].mY, corners[2].mZ),
            DirectX::XMFLOAT2(corners[2].mU, corners[2].mV));
          const DirectX::VertexPositionTexture v3(
            DirectX::XMFLOAT3(corners[3].mX, corners[3].mY, corners[3].mZ),
            DirectX::XMFLOAT2(corners[3].mU, corners[3].mV));
          mMirrorOverlayBatch->DrawQuad(v0, v1, v2, v3);
          drewAny = true;
        }
        flushBatch();
      }
    }

    if (drewAny) {
      auto& slot = mMirrorStaging[freeIdx];
      mImmediateContext->CopyResource(
        slot.mTexture.get(), mMirrorRtTexture.get());
      slot.mWidth = request.mTargetWidth;
      slot.mHeight = request.mTargetHeight;
      slot.mPending = true;
      mLastMirrorSubmitMs = nowMs;
    }
  }

  return producedFrame;
}

SHM::Reader& OpenXRD3D11Kneeboard::GetSHM() { return *mSHM; }

}// namespace VDXROVR
