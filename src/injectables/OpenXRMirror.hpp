// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once

#include <VDXROVR/VRKneeboard.hpp>
#include <VDXROVR/VRMirrorSHM.hpp>
#include <VDXROVR/VRSettings.hpp>

#include <shims/openxr/openxr.h>

#include <Windows.h>

#include <array>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace VDXROVR {

struct VRMirrorTemporalWeights {
  float mCurrentWeight {1.0f};
  float mHistoryWeight {0.0f};
};

class OpenXRMirror final {
 public:
  static constexpr size_t kTemporalRingCapacity = 3;
  static constexpr uint64_t kProjectionHoldGraceMs = 500u;
  static constexpr size_t kMaxOverlayQuads = 48;
  static constexpr size_t kMaxQuadTextures = 8;

  enum class LayerBlendMode : uint8_t {
    Opaque = 0,
    Premultiplied = 1,
    Unpremultiplied = 2,
  };

  enum class QuadPixelFormat : uint8_t {
    BGRA8 = 0,
    RGBA8 = 1,
    R10G10B10A2 = 2,
    RGBA16F = 3,
  };

  struct BlendEyeRect {
    int32_t mDstX0 {0};
    int32_t mDstY0 {0};
    int32_t mDstX1 {0};
    int32_t mDstY1 {0};
  };

  struct BlendLayout {
    BlendEyeRect mLeftDst {};
    BlendEyeRect mRightDst {};
    int32_t mFeatherX0 {0};
    int32_t mFeatherX1 {0};
    float mViewTanLeft {-1.0f};
    float mViewTanRight {1.0f};
    float mViewTanBottom {-1.0f};
    float mViewTanTop {1.0f};
    float mHalfCantYaw {0.0f};
    bool mRightDominant {true};
  };

  struct OverlayQuad {
    XrPosef mPoseInProjSpace {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    float mWidth {0.0f};
    float mHeight {0.0f};
    XrRect2Di mSubRect {};
    float mSubU0 {0.0f};
    float mSubU1 {1.0f};
    uint8_t mEyeVisibility {0};
    XrSwapchain mSwapchain {XR_NULL_HANDLE};
    uint32_t mArrayIndex {0};
    LayerBlendMode mBlendMode {LayerBlendMode::Premultiplied};
    uint8_t mTextureIndex {0};
    bool mIsOwnOverlay {false};
  };

  struct MirrorViewCamera {
    XrPosef mCameraPoseInProj {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    float mTanLeft {-1.0f};
    float mTanRight {1.0f};
    float mTanBottom {-1.0f};
    float mTanTop {1.0f};
    int32_t mViewportX0 {0};
    int32_t mViewportY0 {0};
    int32_t mViewportX1 {1920};
    int32_t mViewportY1 {1080};
    uint8_t mEyeMask {3};
  };

  struct QuadCornerCam {
    float mX {0.0f};
    float mY {0.0f};
    float mZ {0.0f};
    float mU {0.0f};
    float mV {0.0f};
  };

  struct OpaqueContentBounds {
    bool mHasContent {true};
    int32_t mMinX {0};
    int32_t mMinY {0};
    int32_t mMaxX {0};
    int32_t mMaxY {0};
  };

  struct CaptureRequest {
    bool mHasProjection {false};
    uint32_t mPrimaryProjectionIndex {0};
    XrSpace mProjSpace {XR_NULL_HANDLE};
    XrSwapchain mLeftSwapchain {XR_NULL_HANDLE};
    XrRect2Di mLeftRect {};
    uint32_t mLeftArrayIndex {0};
    XrFovf mLeftFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrPosef mLeftPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrQuaternionf mLeftOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    XrSwapchain mRightSwapchain {XR_NULL_HANDLE};
    XrRect2Di mRightRect {};
    uint32_t mRightArrayIndex {0};
    XrFovf mRightFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrPosef mRightPose {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrQuaternionf mRightOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    bool mHasRightEye {false};
    bool mHasOverlayProjection {false};
    XrSwapchain mOvlProjLeftSwapchain {XR_NULL_HANDLE};
    XrRect2Di mOvlProjLeftRect {};
    uint32_t mOvlProjLeftArrayIndex {0};
    XrFovf mOvlProjLeftFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrQuaternionf mOvlProjLeftOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    XrSwapchain mOvlProjRightSwapchain {XR_NULL_HANDLE};
    XrRect2Di mOvlProjRightRect {};
    uint32_t mOvlProjRightArrayIndex {0};
    XrFovf mOvlProjRightFov {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
    XrQuaternionf mOvlProjRightOrientation {0.0f, 0.0f, 0.0f, 1.0f};
    bool mOvlProjHasRightEye {false};
    LayerBlendMode mOvlProjBlendMode {LayerBlendMode::Premultiplied};
    XrSwapchain mOverlaySwapchain {XR_NULL_HANDLE};
    uint32_t mOverlayImageIndex {0};
    bool mHasOverlay {false};
    std::array<OverlayQuad, kMaxOverlayQuads> mOverlayQuads {};
    uint32_t mOverlayQuadCount {0};
    VRMirrorEyeMode mEyeMode {VRMirrorEyeMode::BothRightDominant};
    uint32_t mTargetWidth {1920};
    uint32_t mTargetHeight {1080};
    bool mShowOverlays {true};
  };

  OpenXRMirror() = default;
  ~OpenXRMirror();

  OpenXRMirror(const OpenXRMirror&) = delete;
  OpenXRMirror& operator=(const OpenXRMirror&) = delete;

  [[nodiscard]] static float Smoothstep01(float t) noexcept;

  [[nodiscard]] static XrQuaternionf NormalizeQuat(const XrQuaternionf& q) noexcept;
  [[nodiscard]] static XrQuaternionf QuatMul(
    const XrQuaternionf& a,
    const XrQuaternionf& b) noexcept;
  [[nodiscard]] static XrQuaternionf QuatFromAxisY(float angleRad) noexcept;
  [[nodiscard]] static XrVector3f RotateVector(
    const XrQuaternionf& q,
    const XrVector3f& v) noexcept;
  [[nodiscard]] static XrPosef ComposePose(
    const XrPosef& a,
    const XrPosef& b) noexcept;
  [[nodiscard]] static XrPosef InversePose(const XrPosef& p) noexcept;

  [[nodiscard]] static BlendLayout ComputeBlendLayout(
    const XrFovf& leftFov,
    const XrFovf& rightFov,
    const XrQuaternionf& leftOrientation,
    const XrQuaternionf& rightOrientation,
    uint32_t targetWidth,
    uint32_t targetHeight,
    bool rightDominant) noexcept;

  [[nodiscard]] static uint32_t ComputeMirrorViewCameras(
    VRMirrorEyeMode eyeMode,
    const XrPosef& leftPose,
    const XrFovf& leftFov,
    const XrRect2Di& leftRect,
    uint32_t leftTexW,
    uint32_t leftTexH,
    const XrPosef& rightPose,
    const XrFovf& rightFov,
    const XrRect2Di& rightRect,
    uint32_t rightTexW,
    uint32_t rightTexH,
    bool hasRightEye,
    uint32_t targetWidth,
    uint32_t targetHeight,
    std::array<MirrorViewCamera, 2>& outCameras) noexcept;

  [[nodiscard]] static bool TransformQuadCornersToCameraSpace(
    const OverlayQuad& quad,
    const MirrorViewCamera& camera,
    uint32_t atlasWidth,
    uint32_t atlasHeight,
    std::array<QuadCornerCam, 4>& outCorners) noexcept;

  [[nodiscard]] static LayerBlendMode ResolveLayerBlendMode(
    XrCompositionLayerFlags layerFlags) noexcept;

  [[nodiscard]] static uint32_t TessellateCylinderToQuads(
    const XrCompositionLayerCylinderKHR& cyl,
    const XrPosef& cylPoseInProj,
    bool isOwnOverlay,
    uint32_t maxSegments,
    OverlayQuad* outQuads,
    uint32_t maxOutQuads) noexcept;

  [[nodiscard]] static OpaqueContentBounds ComputeOpaqueContentBounds(
    const uint8_t* srcData,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t srcRowPitch,
    QuadPixelFormat srcFormat,
    LayerBlendMode blendMode) noexcept;

  // Perspective-correct, near-plane clipped software rasterizer supporting
  // Opaque, Premultiplied, and Unpremultiplied OpenXR layer blend modes across
  // BGRA8, RGBA8, R10G10B10A2, and RGBA16F swapchain textures.
  static void CompositeOverlayQuadBgra(
    uint8_t* dstBgra,
    uint32_t dstWidth,
    uint32_t dstHeight,
    const uint8_t* srcData,
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t srcRowPitch,
    QuadPixelFormat srcFormat,
    std::span<const MirrorViewCamera> cameras,
    const OverlayQuad& quad,
    const OpaqueContentBounds* opaqueBounds = nullptr) noexcept;

  static void CompositeOverlayQuadsBgra(
    uint8_t* dstBgra,
    uint32_t dstWidth,
    uint32_t dstHeight,
    const uint8_t* overlayBgra,
    uint32_t overlayWidth,
    uint32_t overlayHeight,
    uint32_t overlayRowPitch,
    std::span<const MirrorViewCamera> cameras,
    std::span<const OverlayQuad> quads) noexcept;

  static void BlendOverlayImageBgra(
    uint8_t* dstBgra,
    const uint8_t* overlayBgra,
    uint32_t width,
    uint32_t height,
    LayerBlendMode blendMode,
    int32_t validX0 = 0,
    int32_t validY0 = 0,
    int32_t validX1 = -1,
    int32_t validY1 = -1) noexcept;

  [[nodiscard]] static VRMirrorTemporalWeights ComputeTemporalWeights(
    size_t availableFrameCount,
    uint8_t temporalStrength,
    bool smoothingEnabled) noexcept;

  [[nodiscard]] bool HasActiveConsumer() noexcept;

  [[nodiscard]] VRMirrorSettings ResolveEffectiveSettings(
    const VRMirrorSettings& appSettings) noexcept;

  [[nodiscard]] bool BuildCaptureRequest(
    const XrFrameEndInfo* originalFrameEndInfo,
    const VRMirrorSettings& effectiveSettings,
    XrSwapchain overlaySwapchain,
    uint32_t overlayImageIndex,
    bool hasOverlay,
    CaptureRequest& outRequest) const noexcept;

  // Blends a newly captured BGRA8 frame into the 3-frame temporal ring
  // using exact VDXR_Mirror temporal blending weights.
  void PushAndBlendTemporalFrameTo(
    std::span<const uint8_t> currentBgra,
    uint32_t width,
    uint32_t height,
    uint8_t temporalStrength,
    bool smoothingEnabled,
    uint8_t* dstBgra);

  void PushAndBlendTemporalFrame(
    std::span<const uint8_t> currentBgra,
    uint32_t width,
    uint32_t height,
    uint8_t temporalStrength,
    bool smoothingEnabled,
    std::vector<uint8_t>& outBgra);

  void PublishEndFrame(
    const XrFrameEndInfo* originalFrameEndInfo,
    std::span<const XrCompositionLayerBaseHeader* const> composedLayers,
    const VRMirrorSettings& effectiveSettings,
    const VRKneeboard::Pose& rawHmdPose,
    float dtSeconds,
    VRMirrorGraphicsApi graphicsApi,
    std::span<const uint8_t> capturedBgra,
    uint32_t capturedWidth,
    uint32_t capturedHeight,
    uint32_t sourceWidth,
    uint32_t sourceHeight) noexcept;

 private:
  struct PendingPublishJob {
    std::vector<uint8_t> mPixels {};
    uint32_t mWidth {0};
    uint32_t mHeight {0};
    uint32_t mSourceWidth {0};
    uint32_t mSourceHeight {0};
    uint64_t mLeftSwapchain {0};
    uint64_t mRightSwapchain {0};
    uint16_t mOverlayCount {0};
    VRMirrorGraphicsApi mGraphicsApi {VRMirrorGraphicsApi::Unknown};
    VRMirrorSettings mEffectiveSettings {};
    VRKneeboard::Pose mStabilizedPose {};
    float mRawAngularSpeedDegS {0.0f};
    float mStabilizedAngularSpeedDegS {0.0f};
    bool mHasJob {false};
  };

  void EnsureSharedMemory() noexcept;
  void EnsurePublishThreadStarted() noexcept;
  void StopPublishThread() noexcept;
  void PublishWorkerLoop() noexcept;
  void WriteHeaderMetadataLocked(
    const VRMirrorSettings& effectiveSettings,
    const VRKneeboard::Pose& stabilizedPose,
    float rawAngularSpeedDegS,
    float stabilizedAngularSpeedDegS,
    VRMirrorGraphicsApi graphicsApi,
    uint32_t outW,
    uint32_t outH,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint64_t leftSwapchain,
    uint64_t rightSwapchain,
    uint16_t overlayCount,
    const VRMirrorTemporalWeights& weights,
    bool publishedPixels,
    uint32_t activeSlot) noexcept;
  void StepStabilizer(
    const VRKneeboard::Pose& rawHmdPose,
    float dtSeconds,
    uint8_t stabilizationStrength,
    bool enabled) noexcept;

  HANDLE mMappingHandle {nullptr};
  VRMirrorSharedBuffer* mSharedBuffer {nullptr};
  uint64_t mFrameSequence {0};
  bool mStabilizerInitialized {false};
  VRKneeboard::Pose mStabilizedPose {};
  VRKneeboard::Pose mLastRawPose {};
  float mRawAngularSpeedDegS {0.0f};
  float mStabilizedAngularSpeedDegS {0.0f};

  std::array<std::vector<uint8_t>, kTemporalRingCapacity> mFrameRing {};
  size_t mRingHead {0};
  size_t mRingCount {0};
  uint32_t mLastFrameWidth {0};
  uint32_t mLastFrameHeight {0};
  uint64_t mLastHeaderPublishMs {0};

  std::mutex mPublishMutex {};
  std::mutex mShmWriteMutex {};
  std::condition_variable mPublishCv {};
  std::thread mPublishThread {};
  bool mPublishStop {false};
  PendingPublishJob mPendingJob {};
  std::vector<uint8_t> mRenderStagingPixels {};
};

}// namespace VDXROVR
