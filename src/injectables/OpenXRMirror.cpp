// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include "OpenXRMirror.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

using namespace DirectX::SimpleMath;

namespace VDXROVR {

namespace {

float QuatAngleDeg(const Quaternion& a, const Quaternion& b) noexcept {
  const float dot = std::clamp(std::abs(a.Dot(b)), 0.0f, 1.0f);
  return DirectX::XMConvertToDegrees(2.0f * std::acos(dot));
}

}// namespace

OpenXRMirror::~OpenXRMirror() {
  this->StopPublishThread();
  if (mSharedBuffer) {
    VRMirrorWriteU64Atomic(&mSharedBuffer->mHeader.mProducerTimestampMs, 0u);
    VRMirrorWriteU32Atomic(&mSharedBuffer->mHeader.mGameProcessId, 0u);
    mSharedBuffer->mHeader.mHasPixelData = 0u;
    UnmapViewOfFile(mSharedBuffer);
    mSharedBuffer = nullptr;
  }
  if (mMappingHandle) {
    CloseHandle(mMappingHandle);
    mMappingHandle = nullptr;
  }
}

void OpenXRMirror::EnsureSharedMemory() noexcept {
  if (mSharedBuffer) {
    return;
  }
  (void)OpenOrCreateVRMirrorSharedMemory(mMappingHandle, mSharedBuffer);
}

bool OpenXRMirror::HasActiveConsumer() noexcept {
  this->EnsureSharedMemory();
  if (!mSharedBuffer) {
    return false;
  }
  return IsVRMirrorConsumerActive(mSharedBuffer->mHeader, GetTickCount64());
}

VRMirrorSettings OpenXRMirror::ResolveEffectiveSettings(
  const VRMirrorSettings& appSettings) noexcept {
  VRMirrorSettings out = appSettings;
  this->EnsureSharedMemory();
  if (!mSharedBuffer) {
    return out;
  }
  const auto& hdr = mSharedBuffer->mHeader;
  const uint32_t eyeOv = VRMirrorReadU32Atomic(&hdr.mConsumerDesiredEyeMode);
  if (eyeOv <= static_cast<uint32_t>(VRMirrorEyeMode::BothRightDominant)) {
    out.mEyeMode = static_cast<VRMirrorEyeMode>(eyeOv);
  }
  const uint32_t resOv = VRMirrorReadU32Atomic(&hdr.mConsumerDesiredResolution);
  if (resOv <= static_cast<uint32_t>(VRMirrorResolution::FHD1080)) {
    out.mResolution = static_cast<VRMirrorResolution>(resOv);
  }
  const uint32_t ovlOv = VRMirrorReadU32Atomic(&hdr.mConsumerDesiredShowOverlays);
  if (ovlOv <= 1u) {
    out.mShowOverlays = (ovlOv != 0u);
  }
  return out;
}

OpenXRMirror::LayerBlendMode OpenXRMirror::ResolveLayerBlendMode(
  const XrCompositionLayerFlags layerFlags) noexcept {
  if ((layerFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0u) {
    return LayerBlendMode::Opaque;
  }
  if ((layerFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT) != 0u) {
    return LayerBlendMode::Unpremultiplied;
  }
  return LayerBlendMode::Premultiplied;
}

uint32_t OpenXRMirror::TessellateCylinderToQuads(
  const XrCompositionLayerCylinderKHR& cyl,
  const XrPosef& cylPoseInProj,
  const bool isOwnOverlay,
  const uint32_t maxSegments,
  OverlayQuad* const outQuads,
  const uint32_t maxOutQuads) noexcept {
  if (
    !outQuads || maxOutQuads == 0u || maxSegments == 0u
    || !static_cast<bool>(cyl.subImage.swapchain)
    || !(cyl.radius > 1e-4f) || !(cyl.centralAngle > 1e-4f)
    || !(cyl.aspectRatio > 1e-4f)
    || !std::isfinite(cyl.radius) || !std::isfinite(cyl.centralAngle)
    || !std::isfinite(cyl.aspectRatio)) {
    return 0u;
  }

  const float clampedAngle = std::clamp(cyl.centralAngle, 1e-4f, 6.2831853f);
  const float arcLength = cyl.radius * clampedAngle;
  const float height = arcLength / cyl.aspectRatio;
  if (!(height > 1e-4f) || !std::isfinite(height)) {
    return 0u;
  }

  const uint32_t cap = (std::min)(maxSegments, maxOutQuads);
  const uint32_t idealSegs =
    static_cast<uint32_t>(std::ceil(clampedAngle / 0.14f));
  const uint32_t segCount = std::clamp(idealSegs, 1u, cap);
  const float dAngle = clampedAngle / static_cast<float>(segCount);
  const float halfDA = 0.5f * dAngle;
  const float chordWidth = 2.0f * cyl.radius * std::sin(halfDA);
  const float midRadius = cyl.radius * std::cos(halfDA);
  if (!(chordWidth > 1e-5f)) {
    return 0u;
  }

  uint8_t eyeVis = 0u;
  if (cyl.eyeVisibility == XR_EYE_VISIBILITY_LEFT) {
    eyeVis = 1u;
  } else if (cyl.eyeVisibility == XR_EYE_VISIBILITY_RIGHT) {
    eyeVis = 2u;
  }
  const LayerBlendMode blendMode = ResolveLayerBlendMode(cyl.layerFlags);

  for (uint32_t i = 0u; i < segCount; ++i) {
    const float aMid =
      (-0.5f * clampedAngle) + ((static_cast<float>(i) + 0.5f) * dAngle);
    const XrPosef segLocal {
      .orientation = QuatFromAxisY(-aMid),
      .position = {
        midRadius * std::sin(aMid),
        0.0f,
        -midRadius * std::cos(aMid),
      },
    };
    outQuads[i] = OverlayQuad {
      .mPoseInProjSpace = ComposePose(cylPoseInProj, segLocal),
      .mWidth = chordWidth,
      .mHeight = height,
      .mSubRect = cyl.subImage.imageRect,
      .mSubU0 = static_cast<float>(i) / static_cast<float>(segCount),
      .mSubU1 = static_cast<float>(i + 1u) / static_cast<float>(segCount),
      .mEyeVisibility = eyeVis,
      .mSwapchain = cyl.subImage.swapchain,
      .mArrayIndex = cyl.subImage.imageArrayIndex,
      .mBlendMode = blendMode,
      .mTextureIndex = 0u,
      .mIsOwnOverlay = isOwnOverlay,
    };
  }
  return segCount;
}

bool OpenXRMirror::BuildCaptureRequest(
  const XrFrameEndInfo* originalFrameEndInfo,
  const VRMirrorSettings& effectiveSettings,
  const XrSwapchain overlaySwapchain,
  const uint32_t overlayImageIndex,
  const bool hasOverlay,
  CaptureRequest& outRequest) const noexcept {
  if (!originalFrameEndInfo) {
    return false;
  }

  outRequest = {};
  bool hasGameUiLayer = false;

  if (originalFrameEndInfo->layers && originalFrameEndInfo->layerCount > 0u) {
    for (uint32_t i = 0; i < originalFrameEndInfo->layerCount; ++i) {
      const auto* layer = originalFrameEndInfo->layers[i];
      if (!layer) {
        continue;
      }
      if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
        const auto* proj =
          reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        if (
          proj->viewCount < 1u || !proj->views
          || !static_cast<bool>(proj->views[0].subImage.swapchain)) {
          continue;
        }
        if (!outRequest.mHasProjection) {
          outRequest.mHasProjection = true;
          outRequest.mPrimaryProjectionIndex = i;
          outRequest.mProjSpace = proj->space;
          outRequest.mLeftSwapchain = proj->views[0].subImage.swapchain;
          outRequest.mLeftRect = proj->views[0].subImage.imageRect;
          outRequest.mLeftArrayIndex = proj->views[0].subImage.imageArrayIndex;
          outRequest.mLeftFov = proj->views[0].fov;
          outRequest.mLeftPose = proj->views[0].pose;
          outRequest.mLeftOrientation = proj->views[0].pose.orientation;
          if (
            proj->viewCount >= 2u
            && static_cast<bool>(proj->views[1].subImage.swapchain)) {
            outRequest.mRightSwapchain = proj->views[1].subImage.swapchain;
            outRequest.mRightRect = proj->views[1].subImage.imageRect;
            outRequest.mRightArrayIndex = proj->views[1].subImage.imageArrayIndex;
            outRequest.mRightFov = proj->views[1].fov;
            outRequest.mRightPose = proj->views[1].pose;
            outRequest.mRightOrientation = proj->views[1].pose.orientation;
            outRequest.mHasRightEye = true;
          } else {
            outRequest.mRightSwapchain = outRequest.mLeftSwapchain;
            outRequest.mRightRect = outRequest.mLeftRect;
            outRequest.mRightArrayIndex = outRequest.mLeftArrayIndex;
            outRequest.mRightFov = outRequest.mLeftFov;
            outRequest.mRightPose = outRequest.mLeftPose;
            outRequest.mRightOrientation = outRequest.mLeftOrientation;
            outRequest.mHasRightEye = false;
          }
        } else if (!outRequest.mHasOverlayProjection) {
          outRequest.mHasOverlayProjection = true;
          outRequest.mOvlProjLeftSwapchain = proj->views[0].subImage.swapchain;
          outRequest.mOvlProjLeftRect = proj->views[0].subImage.imageRect;
          outRequest.mOvlProjLeftArrayIndex = proj->views[0].subImage.imageArrayIndex;
          outRequest.mOvlProjLeftFov = proj->views[0].fov;
          outRequest.mOvlProjLeftOrientation = proj->views[0].pose.orientation;
          outRequest.mOvlProjBlendMode = ResolveLayerBlendMode(layer->layerFlags);
          if (
            proj->viewCount >= 2u
            && static_cast<bool>(proj->views[1].subImage.swapchain)) {
            outRequest.mOvlProjRightSwapchain = proj->views[1].subImage.swapchain;
            outRequest.mOvlProjRightRect = proj->views[1].subImage.imageRect;
            outRequest.mOvlProjRightArrayIndex = proj->views[1].subImage.imageArrayIndex;
            outRequest.mOvlProjRightFov = proj->views[1].fov;
            outRequest.mOvlProjRightOrientation = proj->views[1].pose.orientation;
            outRequest.mOvlProjHasRightEye = true;
          } else {
            outRequest.mOvlProjRightSwapchain = outRequest.mOvlProjLeftSwapchain;
            outRequest.mOvlProjRightRect = outRequest.mOvlProjLeftRect;
            outRequest.mOvlProjRightArrayIndex = outRequest.mOvlProjLeftArrayIndex;
            outRequest.mOvlProjRightFov = outRequest.mOvlProjLeftFov;
            outRequest.mOvlProjRightOrientation = outRequest.mOvlProjLeftOrientation;
            outRequest.mOvlProjHasRightEye = false;
          }
        }
      } else if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
        const auto* quad =
          reinterpret_cast<const XrCompositionLayerQuad*>(layer);
        if (
          static_cast<bool>(quad->subImage.swapchain)
          && quad->size.width > 1e-4f && quad->size.height > 1e-4f) {
          hasGameUiLayer = true;
        }
      } else if (layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
        const auto* cyl =
          reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer);
        if (
          static_cast<bool>(cyl->subImage.swapchain)
          && cyl->radius > 1e-4f && cyl->centralAngle > 1e-4f
          && cyl->aspectRatio > 1e-4f) {
          hasGameUiLayer = true;
        }
      }
    }
  }

  const bool hasVisibleOwnOverlay =
    hasOverlay && effectiveSettings.mShowOverlays
    && static_cast<bool>(overlaySwapchain);
  if (!outRequest.mHasProjection && !hasGameUiLayer && !hasVisibleOwnOverlay) {
    return false;
  }

  outRequest.mOverlaySwapchain = overlaySwapchain;
  outRequest.mOverlayImageIndex = overlayImageIndex;
  outRequest.mHasOverlay = hasVisibleOwnOverlay;
  outRequest.mEyeMode = effectiveSettings.mEyeMode;
  outRequest.mTargetWidth =
    (effectiveSettings.mResolution == VRMirrorResolution::HD720) ? 1280u : 1920u;
  outRequest.mTargetHeight =
    (effectiveSettings.mResolution == VRMirrorResolution::HD720) ? 720u : 1080u;
  outRequest.mShowOverlays = effectiveSettings.mShowOverlays;
  return true;
}

float OpenXRMirror::Smoothstep01(const float t) noexcept {
  const float x = std::clamp(t, 0.0f, 1.0f);
  return x * x * (3.0f - (2.0f * x));
}

OpenXRMirror::BlendLayout OpenXRMirror::ComputeBlendLayout(
  const XrFovf& leftFov,
  const XrFovf& rightFov,
  const XrQuaternionf& leftOrientation,
  const XrQuaternionf& rightOrientation,
  const uint32_t targetWidth,
  const uint32_t targetHeight,
  const bool rightDominant) noexcept {
  const auto safeW = static_cast<int32_t>((std::max)(1u, targetWidth));
  const auto safeH = static_cast<int32_t>((std::max)(1u, targetHeight));

  // Extract half relative yaw between eye orientations for canted HMDs
  // qRel = inverse(qL) * qR
  const float lw = leftOrientation.w;
  const float lx = leftOrientation.x;
  const float ly = leftOrientation.y;
  const float lz = leftOrientation.z;
  const float rw = rightOrientation.w;
  const float rx = rightOrientation.x;
  const float ry = rightOrientation.y;
  const float rz = rightOrientation.z;
  const float lNormSq = (lx * lx) + (ly * ly) + (lz * lz) + (lw * lw);
  const float rNormSq = (rx * rx) + (ry * ry) + (rz * rz) + (rw * rw);
  float halfCantYaw = 0.0f;
  if (lNormSq > 1e-6f && rNormSq > 1e-6f) {
    float relW = (lw * rw) + (lx * rx) + (ly * ry) + (lz * rz);
    float relY = (lw * ry) + (lx * rz) - (ly * rw) - (lz * rx);
    if (relW < 0.0f) {
      relW = -relW;
      relY = -relY;
    }
    const float yawRad = 2.0f * std::atan2(relY, relW);
    if (std::isfinite(yawRad)) {
      halfCantYaw = std::clamp(yawRad * 0.5f, -0.45f, 0.45f);
    }
  }

  constexpr float kMaxAngle = 1.48f;
  const auto safeTan = [](const float rad, const float fallback) noexcept {
    if (!std::isfinite(rad)) {
      return fallback;
    }
    return std::tan(std::clamp(rad, -kMaxAngle, kMaxAngle));
  };

  float lTanL = safeTan(leftFov.angleLeft + halfCantYaw, -1.0f);
  float lTanR = safeTan(leftFov.angleRight + halfCantYaw, 1.0f);
  float lTanU = safeTan(leftFov.angleUp, 1.0f);
  float lTanD = safeTan(leftFov.angleDown, -1.0f);
  if (!(lTanR > lTanL + 1e-3f) || !(lTanU > lTanD + 1e-3f)) {
    lTanL = -1.0f;
    lTanR = 1.0f;
    lTanU = 1.0f;
    lTanD = -1.0f;
  }

  float rTanL = safeTan(rightFov.angleLeft - halfCantYaw, -1.0f);
  float rTanR = safeTan(rightFov.angleRight - halfCantYaw, 1.0f);
  float rTanU = safeTan(rightFov.angleUp, 1.0f);
  float rTanD = safeTan(rightFov.angleDown, -1.0f);
  if (!(rTanR > rTanL + 1e-3f) || !(rTanU > rTanD + 1e-3f)) {
    rTanL = -1.0f;
    rTanR = 1.0f;
    rTanU = 1.0f;
    rTanD = -1.0f;
  }

  const float unionL = (std::min)(lTanL, rTanL);
  const float unionR = (std::max)(lTanR, rTanR);
  const float commonD = (std::max)(lTanD, rTanD);
  const float commonU = (std::min)(lTanU, rTanU);
  const float unionD = (commonU > commonD + 0.1f) ? commonD : (std::min)(lTanD, rTanD);
  const float unionU = (commonU > commonD + 0.1f) ? commonU : (std::max)(lTanU, rTanU);

  const float unionW = (std::max)(1e-3f, unionR - unionL);
  const float unionH = (std::max)(1e-3f, unionU - unionD);

  // Overscan-crop outer temporal margins (17% each side) and vertical guard (8%)
  // so Quest 2/3 (including 21-deg rotated pancake lenses) and VDXR Hidden Area
  // Masks stay strictly outside all 4 corners in native 16:9 (no stretch).
  constexpr float kOuterTemporalCrop = 0.17f;
  constexpr float kVerticalEdgeCrop = 0.08f;
  const float safeL = unionL + (unionW * kOuterTemporalCrop);
  const float safeR = unionR - (unionW * kOuterTemporalCrop);
  const float safeD = unionD + (unionH * kVerticalEdgeCrop);
  const float safeU = unionU - (unionH * kVerticalEdgeCrop);
  const float safeBoxW = (std::max)(1e-3f, safeR - safeL);
  const float safeBoxH = (std::max)(1e-3f, safeU - safeD);

  const float targetAspect =
    static_cast<float>(safeW) / static_cast<float>(safeH);
  const float safeAspect = safeBoxW / safeBoxH;

  // Strictly inward crop to native 16:9 (1:1 tangent aspect, zero sidebars).
  float viewL = safeL;
  float viewR = safeR;
  float viewD = safeD;
  float viewU = safeU;
  if (safeAspect < targetAspect) {
    const float croppedH = safeBoxW / targetAspect;
    const float midY = 0.5f * (safeD + safeU);
    viewD = midY - (0.5f * croppedH);
    viewU = midY + (0.5f * croppedH);
  } else if (safeAspect > targetAspect) {
    const float croppedW = safeBoxH * targetAspect;
    const float midX = 0.5f * (safeL + safeR);
    viewL = midX - (0.5f * croppedW);
    viewR = midX + (0.5f * croppedW);
  }

  const float viewW = (std::max)(1e-4f, viewR - viewL);
  const float viewH = (std::max)(1e-4f, viewU - viewD);

  const auto projectEye = [&](const float tL,
                              const float tR,
                              const float tD,
                              const float tU) noexcept -> BlendEyeRect {
    const int32_t x0 = static_cast<int32_t>(
      std::lround(((tL - viewL) / viewW) * static_cast<float>(safeW)));
    const int32_t x1 = static_cast<int32_t>(
      std::lround(((tR - viewL) / viewW) * static_cast<float>(safeW)));
    const int32_t y0 = static_cast<int32_t>(
      std::lround(((viewU - tU) / viewH) * static_cast<float>(safeH)));
    const int32_t y1 = static_cast<int32_t>(
      std::lround(((viewU - tD) / viewH) * static_cast<float>(safeH)));
    return BlendEyeRect {
      .mDstX0 = x0,
      .mDstY0 = y0,
      .mDstX1 = (std::max)(x0 + 1, x1),
      .mDstY1 = (std::max)(y0 + 1, y1),
    };
  };

  BlendLayout out {};
  out.mLeftDst = projectEye(lTanL, lTanR, lTanD, lTanU);
  out.mRightDst = projectEye(rTanL, rTanR, rTanD, rTanU);
  out.mViewTanLeft = viewL;
  out.mViewTanRight = viewR;
  out.mViewTanBottom = viewD;
  out.mViewTanTop = viewU;
  out.mHalfCantYaw = halfCantYaw;
  out.mRightDominant = rightDominant;

  const int32_t rawOverlapW =
    (std::min)(out.mLeftDst.mDstX1, out.mRightDst.mDstX1)
    - (std::max)(out.mLeftDst.mDstX0, out.mRightDst.mDstX0);

  if (rawOverlapW <= 4) {
    const int32_t mid = safeW / 2;
    out.mFeatherX0 = mid;
    out.mFeatherX1 = mid;
    return out;
  }

  // Anchor nasal guard and tight 3.5% feather strip to the dominant eye's ACTUAL
  // unclamped nasal edge so close objects (weapons/hands) are never smeared by
  // stereo parallax when the dominant eye already covers the frame.
  const int32_t domFullW = (std::max)(
    1,
    rightDominant
      ? (out.mRightDst.mDstX1 - out.mRightDst.mDstX0)
      : (out.mLeftDst.mDstX1 - out.mLeftDst.mDstX0));
  const int32_t nasalGuard = (std::max)(
    4, static_cast<int32_t>(std::lround(static_cast<float>(domFullW) * 0.035f)));
  const int32_t featherW = std::clamp(
    static_cast<int32_t>(std::lround(static_cast<float>(safeW) * 0.035f)),
    16,
    96);

  if (rightDominant) {
    const int32_t rawF0 = out.mRightDst.mDstX0 + nasalGuard;
    const int32_t rawF1 = rawF0 + featherW;
    out.mFeatherX0 = std::clamp(rawF0, 0, safeW);
    out.mFeatherX1 = std::clamp(rawF1, out.mFeatherX0, safeW);
  } else {
    const int32_t rawF1 = out.mLeftDst.mDstX1 - nasalGuard;
    const int32_t rawF0 = rawF1 - featherW;
    out.mFeatherX1 = std::clamp(rawF1, 0, safeW);
    out.mFeatherX0 = std::clamp(rawF0, 0, out.mFeatherX1);
  }

  return out;
}

XrQuaternionf OpenXRMirror::NormalizeQuat(const XrQuaternionf& q) noexcept {
  const float len = std::sqrt(
    (q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w));
  if (!std::isfinite(len) || len < 1e-6f) {
    return {0.0f, 0.0f, 0.0f, 1.0f};
  }
  const float inv = 1.0f / len;
  return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

XrQuaternionf OpenXRMirror::QuatMul(
  const XrQuaternionf& a,
  const XrQuaternionf& b) noexcept {
  return NormalizeQuat({
    (a.w * b.x) + (a.x * b.w) + (a.y * b.z) - (a.z * b.y),
    (a.w * b.y) - (a.x * b.z) + (a.y * b.w) + (a.z * b.x),
    (a.w * b.z) + (a.x * b.y) - (a.y * b.x) + (a.z * b.w),
    (a.w * b.w) - (a.x * b.x) - (a.y * b.y) - (a.z * b.z),
  });
}

XrQuaternionf OpenXRMirror::QuatFromAxisY(const float angleRad) noexcept {
  const float half = 0.5f * angleRad;
  return {0.0f, std::sin(half), 0.0f, std::cos(half)};
}

XrVector3f OpenXRMirror::RotateVector(
  const XrQuaternionf& qIn,
  const XrVector3f& v) noexcept {
  const auto q = NormalizeQuat(qIn);
  const float tx = 2.0f * ((q.y * v.z) - (q.z * v.y));
  const float ty = 2.0f * ((q.z * v.x) - (q.x * v.z));
  const float tz = 2.0f * ((q.x * v.y) - (q.y * v.x));
  return {
    v.x + (q.w * tx) + ((q.y * tz) - (q.z * ty)),
    v.y + (q.w * ty) + ((q.z * tx) - (q.x * tz)),
    v.z + (q.w * tz) + ((q.x * ty) - (q.y * tx)),
  };
}

XrPosef OpenXRMirror::ComposePose(
  const XrPosef& a,
  const XrPosef& b) noexcept {
  const auto rp = RotateVector(a.orientation, b.position);
  return {
    .orientation = QuatMul(a.orientation, b.orientation),
    .position = {
      a.position.x + rp.x,
      a.position.y + rp.y,
      a.position.z + rp.z,
    },
  };
}

XrPosef OpenXRMirror::InversePose(const XrPosef& p) noexcept {
  const auto q = NormalizeQuat(p.orientation);
  const XrQuaternionf qInv {-q.x, -q.y, -q.z, q.w};
  const XrVector3f negP {-p.position.x, -p.position.y, -p.position.z};
  return {
    .orientation = qInv,
    .position = RotateVector(qInv, negP),
  };
}

uint32_t OpenXRMirror::ComputeMirrorViewCameras(
  const VRMirrorEyeMode eyeMode,
  const XrPosef& leftPose,
  const XrFovf& leftFov,
  const XrRect2Di& leftRect,
  const uint32_t leftTexW,
  const uint32_t leftTexH,
  const XrPosef& rightPose,
  const XrFovf& rightFov,
  const XrRect2Di& rightRect,
  const uint32_t rightTexW,
  const uint32_t rightTexH,
  const bool hasRightEye,
  const uint32_t targetWidth,
  const uint32_t targetHeight,
  std::array<MirrorViewCamera, 2>& outCameras) noexcept {
  const int32_t tgtW = static_cast<int32_t>((std::max)(1u, targetWidth));
  const int32_t tgtH = static_cast<int32_t>((std::max)(1u, targetHeight));

  const auto computeCroppedFrustum = [](const XrFovf& fov,
                                        const XrRect2Di& rect,
                                        const uint32_t texW,
                                        const uint32_t texH,
                                        const float targetAspect,
                                        MirrorViewCamera& cam) noexcept {
    constexpr float kMaxA = 1.48f;
    const auto sTan = [](const float rad, const float fb) noexcept {
      return std::isfinite(rad) ? std::tan(std::clamp(rad, -kMaxA, kMaxA)) : fb;
    };
    float eL = sTan(fov.angleLeft, -1.0f);
    float eR = sTan(fov.angleRight, 1.0f);
    float eU = sTan(fov.angleUp, 1.0f);
    float eD = sTan(fov.angleDown, -1.0f);
    if (!(eR > eL + 1e-3f) || !(eU > eD + 1e-3f)) {
      eL = -1.0f;
      eR = 1.0f;
      eU = 1.0f;
      eD = -1.0f;
    }
    const int32_t safeTexW = static_cast<int32_t>((std::max)(1u, texW));
    const int32_t safeTexH = static_cast<int32_t>((std::max)(1u, texH));
    const int32_t rx = std::clamp(rect.offset.x, 0, safeTexW);
    const int32_t ry = std::clamp(rect.offset.y, 0, safeTexH);
    const int32_t rw = (rect.extent.width > 0)
      ? std::clamp(rect.extent.width, 1, (std::max)(1, safeTexW - rx))
      : (std::max)(1, safeTexW - rx);
    const int32_t rh = (rect.extent.height > 0)
      ? std::clamp(rect.extent.height, 1, (std::max)(1, safeTexH - ry))
      : (std::max)(1, safeTexH - ry);

    const float srcAspect =
      static_cast<float>(rw) / static_cast<float>((std::max)(1, rh));
    float u0 = 0.0f;
    float u1 = 1.0f;
    float v0 = 0.0f;
    float v1 = 1.0f;
    if (srcAspect > targetAspect + 1e-4f) {
      const float keepFrac = std::clamp(targetAspect / srcAspect, 1e-3f, 1.0f);
      u0 = 0.5f * (1.0f - keepFrac);
      u1 = 1.0f - u0;
    } else if (srcAspect < targetAspect - 1e-4f) {
      const float keepFrac = std::clamp(srcAspect / targetAspect, 1e-3f, 1.0f);
      v0 = 0.5f * (1.0f - keepFrac);
      v1 = 1.0f - v0;
    }
    cam.mTanLeft = eL + (u0 * (eR - eL));
    cam.mTanRight = eL + (u1 * (eR - eL));
    cam.mTanTop = eU - (v0 * (eU - eD));
    cam.mTanBottom = eU - (v1 * (eU - eD));
  };

  if (IsVRMirrorBlendedEyeMode(eyeMode) && hasRightEye) {
    const bool rightDom = (eyeMode == VRMirrorEyeMode::BothRightDominant);
    const auto layout = ComputeBlendLayout(
      leftFov,
      rightFov,
      leftPose.orientation,
      rightPose.orientation,
      static_cast<uint32_t>(tgtW),
      static_cast<uint32_t>(tgtH),
      rightDom);
    const XrPosef& domPose = rightDom ? rightPose : leftPose;
    const float yawToMid = rightDom ? -layout.mHalfCantYaw : layout.mHalfCantYaw;
    MirrorViewCamera cam {};
    cam.mCameraPoseInProj = {
      .orientation = QuatMul(domPose.orientation, QuatFromAxisY(yawToMid)),
      .position = domPose.position,
    };
    cam.mTanLeft = layout.mViewTanLeft;
    cam.mTanRight = layout.mViewTanRight;
    cam.mTanBottom = layout.mViewTanBottom;
    cam.mTanTop = layout.mViewTanTop;
    cam.mViewportX0 = 0;
    cam.mViewportY0 = 0;
    cam.mViewportX1 = tgtW;
    cam.mViewportY1 = tgtH;
    cam.mEyeMask = rightDom ? 2u : 1u;
    outCameras[0] = cam;
    return 1u;
  }

  if (eyeMode == VRMirrorEyeMode::Both && hasRightEye) {
    const int32_t halfW = (std::max)(1, tgtW / 2);
    MirrorViewCamera camL {};
    camL.mCameraPoseInProj = leftPose;
    computeCroppedFrustum(
      leftFov,
      leftRect,
      leftTexW,
      leftTexH,
      static_cast<float>(halfW) / static_cast<float>(tgtH),
      camL);
    camL.mViewportX0 = 0;
    camL.mViewportY0 = 0;
    camL.mViewportX1 = halfW;
    camL.mViewportY1 = tgtH;
    camL.mEyeMask = 1u;

    MirrorViewCamera camR {};
    camR.mCameraPoseInProj = rightPose;
    computeCroppedFrustum(
      rightFov,
      rightRect,
      rightTexW,
      rightTexH,
      static_cast<float>((std::max)(1, tgtW - halfW)) / static_cast<float>(tgtH),
      camR);
    camR.mViewportX0 = halfW;
    camR.mViewportY0 = 0;
    camR.mViewportX1 = tgtW;
    camR.mViewportY1 = tgtH;
    camR.mEyeMask = 2u;

    outCameras[0] = camL;
    outCameras[1] = camR;
    return 2u;
  }

  const bool useRight = (eyeMode == VRMirrorEyeMode::Right) && hasRightEye;
  MirrorViewCamera cam {};
  cam.mCameraPoseInProj = useRight ? rightPose : leftPose;
  computeCroppedFrustum(
    useRight ? rightFov : leftFov,
    useRight ? rightRect : leftRect,
    useRight ? rightTexW : leftTexW,
    useRight ? rightTexH : leftTexH,
    static_cast<float>(tgtW) / static_cast<float>(tgtH),
    cam);
  cam.mViewportX0 = 0;
  cam.mViewportY0 = 0;
  cam.mViewportX1 = tgtW;
  cam.mViewportY1 = tgtH;
  cam.mEyeMask = useRight ? 2u : 1u;
  outCameras[0] = cam;
  return 1u;
}

bool OpenXRMirror::TransformQuadCornersToCameraSpace(
  const OverlayQuad& quad,
  const MirrorViewCamera& camera,
  const uint32_t atlasWidth,
  const uint32_t atlasHeight,
  std::array<QuadCornerCam, 4>& outCorners) noexcept {
  if (
    quad.mWidth <= 1e-4f || quad.mHeight <= 1e-4f || atlasWidth == 0u
    || atlasHeight == 0u) {
    return false;
  }
  if (quad.mEyeVisibility == 1u && (camera.mEyeMask & 1u) == 0u) {
    return false;
  }
  if (quad.mEyeVisibility == 2u && (camera.mEyeMask & 2u) == 0u) {
    return false;
  }

  const auto invCam = InversePose(camera.mCameraPoseInProj);
  const auto quadInCam = ComposePose(invCam, quad.mPoseInProjSpace);

  const float hw = 0.5f * quad.mWidth;
  const float hh = 0.5f * quad.mHeight;
  const float invW = 1.0f / static_cast<float>(atlasWidth);
  const float invH = 1.0f / static_cast<float>(atlasHeight);

  const float sx0 = static_cast<float>(
    std::clamp(quad.mSubRect.offset.x, 0, static_cast<int32_t>(atlasWidth)));
  const float sy0 = static_cast<float>(
    std::clamp(quad.mSubRect.offset.y, 0, static_cast<int32_t>(atlasHeight)));
  const float sw = static_cast<float>(
    (quad.mSubRect.extent.width > 0)
      ? std::clamp(
          quad.mSubRect.extent.width,
          1,
          (std::max)(1, static_cast<int32_t>(atlasWidth) - static_cast<int32_t>(sx0)))
      : (std::max)(1, static_cast<int32_t>(atlasWidth) - static_cast<int32_t>(sx0)));
  const float sh = static_cast<float>(
    (quad.mSubRect.extent.height > 0)
      ? std::clamp(
          quad.mSubRect.extent.height,
          1,
          (std::max)(1, static_cast<int32_t>(atlasHeight) - static_cast<int32_t>(sy0)))
      : (std::max)(1, static_cast<int32_t>(atlasHeight) - static_cast<int32_t>(sy0)));

  // Half-texel inset prevents linear sampling bleed from neighboring atlas cells
  const float padX = (sw > 2.0f) ? 0.5f : 0.0f;
  const float padY = (sh > 2.0f) ? 0.5f : 0.0f;
  const float baseU0 = (sx0 + padX) * invW;
  const float baseU1 = (sx0 + sw - padX) * invW;
  const float spanU = baseU1 - baseU0;
  const float subU0 = std::clamp(quad.mSubU0, 0.0f, 1.0f);
  const float subU1 = std::clamp(quad.mSubU1, subU0, 1.0f);
  const float u0 = baseU0 + (spanU * subU0);
  const float u1 = baseU0 + (spanU * subU1);
  const float v0 = (sy0 + padY) * invH;
  const float v1 = (sy0 + sh - padY) * invH;

  const std::array<XrVector3f, 4> localPts {{
    {-hw, hh, 0.0f},  // TL
    {hw, hh, 0.0f},   // TR
    {hw, -hh, 0.0f},  // BR
    {-hw, -hh, 0.0f}, // BL
  }};
  const std::array<float, 4> us {u0, u1, u1, u0};
  const std::array<float, 4> vs {v0, v0, v1, v1};

  for (size_t i = 0; i < 4; ++i) {
    const auto rp = RotateVector(quadInCam.orientation, localPts[i]);
    outCorners[i] = {
      .mX = quadInCam.position.x + rp.x,
      .mY = quadInCam.position.y + rp.y,
      .mZ = quadInCam.position.z + rp.z,
      .mU = us[i],
      .mV = vs[i],
    };
  }
  return true;
}

namespace {

inline float HalfToFloatMir(const uint16_t h) noexcept {
  const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x03FFu;
  uint32_t bits = 0u;
  if (exp == 0u) {
    if (mant == 0u) {
      bits = sign;
    } else {
      uint32_t m = mant;
      uint32_t e = 127u - 14u;
      while ((m & 0x0400u) == 0u) {
        m <<= 1;
        --e;
      }
      m &= 0x03FFu;
      bits = sign | (e << 23) | (m << 13);
    }
  } else if (exp == 31u) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
  }
  float f = 0.0f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

inline float LinearToSrgb255(const float linear) noexcept {
  const float c = std::clamp(linear, 0.0f, 1.0f);
  const float s = (c <= 0.0031308f)
    ? (12.92f * c)
    : ((1.055f * std::pow(c, 1.0f / 2.4f)) - 0.055f);
  return std::clamp(s * 255.0f, 0.0f, 255.0f);
}

inline void SampleQuadTexel(
  const uint8_t* const row,
  const int32_t x,
  const OpenXRMirror::QuadPixelFormat fmt,
  float& outB,
  float& outG,
  float& outR,
  float& outA) noexcept {
  switch (fmt) {
    case OpenXRMirror::QuadPixelFormat::BGRA8: {
      const uint8_t* const p = row + (static_cast<size_t>(x) * 4u);
      outB = static_cast<float>(p[0]);
      outG = static_cast<float>(p[1]);
      outR = static_cast<float>(p[2]);
      outA = static_cast<float>(p[3]);
      return;
    }
    case OpenXRMirror::QuadPixelFormat::RGBA8: {
      const uint8_t* const p = row + (static_cast<size_t>(x) * 4u);
      outR = static_cast<float>(p[0]);
      outG = static_cast<float>(p[1]);
      outB = static_cast<float>(p[2]);
      outA = static_cast<float>(p[3]);
      return;
    }
    case OpenXRMirror::QuadPixelFormat::R10G10B10A2: {
      uint32_t v = 0u;
      std::memcpy(&v, row + (static_cast<size_t>(x) * 4u), sizeof(v));
      outR = static_cast<float>(v & 0x3FFu) * (255.0f / 1023.0f);
      outG = static_cast<float>((v >> 10) & 0x3FFu) * (255.0f / 1023.0f);
      outB = static_cast<float>((v >> 20) & 0x3FFu) * (255.0f / 1023.0f);
      outA = static_cast<float>((v >> 30) & 0x3u) * (255.0f / 3.0f);
      return;
    }
    case OpenXRMirror::QuadPixelFormat::RGBA16F: {
      uint16_t h[4] {};
      std::memcpy(h, row + (static_cast<size_t>(x) * 8u), sizeof(h));
      outR = LinearToSrgb255(HalfToFloatMir(h[0]));
      outG = LinearToSrgb255(HalfToFloatMir(h[1]));
      outB = LinearToSrgb255(HalfToFloatMir(h[2]));
      outA = std::clamp(HalfToFloatMir(h[3]), 0.0f, 1.0f) * 255.0f;
      return;
    }
  }
}

}// namespace

OpenXRMirror::OpaqueContentBounds OpenXRMirror::ComputeOpaqueContentBounds(
  const uint8_t* const srcData,
  const uint32_t srcWidth,
  const uint32_t srcHeight,
  const uint32_t srcRowPitch,
  const QuadPixelFormat srcFormat,
  const LayerBlendMode blendMode) noexcept {
  OpaqueContentBounds out {};
  if (!srcData || srcWidth == 0u || srcHeight == 0u || srcRowPitch == 0u) {
    out.mHasContent = false;
    return out;
  }
  const int32_t w = static_cast<int32_t>(srcWidth);
  const int32_t h = static_cast<int32_t>(srcHeight);
  if (blendMode == LayerBlendMode::Opaque) {
    out.mHasContent = true;
    out.mMinX = 0;
    out.mMinY = 0;
    out.mMaxX = w - 1;
    out.mMaxY = h - 1;
    return out;
  }

  int32_t minX = w;
  int32_t minY = h;
  int32_t maxX = -1;
  int32_t maxY = -1;

  if (srcFormat == QuadPixelFormat::BGRA8 || srcFormat == QuadPixelFormat::RGBA8) {
    const uint32_t mask =
      (blendMode == LayerBlendMode::Unpremultiplied) ? 0xFF000000u : 0xFFFFFFFFu;
    for (int32_t y = 0; y < h; ++y) {
      const uint8_t* const row = srcData + (static_cast<size_t>(y) * srcRowPitch);
      int32_t rowFirst = -1;
      int32_t rowLast = -1;
      int32_t x = 0;
      for (; x + 4 <= w; x += 4) {
        uint32_t p0 = 0u, p1 = 0u, p2 = 0u, p3 = 0u;
        const uint8_t* const ptr = row + (static_cast<size_t>(x) * 4u);
        std::memcpy(&p0, ptr, 4u);
        std::memcpy(&p1, ptr + 4u, 4u);
        std::memcpy(&p2, ptr + 8u, 4u);
        std::memcpy(&p3, ptr + 12u, 4u);
        if (((p0 | p1 | p2 | p3) & mask) == 0u) {
          continue;
        }
        if ((p0 & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x;
          }
          rowLast = x;
        }
        if ((p1 & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x + 1;
          }
          rowLast = x + 1;
        }
        if ((p2 & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x + 2;
          }
          rowLast = x + 2;
        }
        if ((p3 & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x + 3;
          }
          rowLast = x + 3;
        }
      }
      for (; x < w; ++x) {
        uint32_t p = 0u;
        std::memcpy(&p, row + (static_cast<size_t>(x) * 4u), 4u);
        if ((p & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x;
          }
          rowLast = x;
        }
      }
      if (rowFirst >= 0) {
        if (y < minY) {
          minY = y;
        }
        maxY = y;
        if (rowFirst < minX) {
          minX = rowFirst;
        }
        if (rowLast > maxX) {
          maxX = rowLast;
        }
      }
    }
  } else if (srcFormat == QuadPixelFormat::R10G10B10A2) {
    const uint32_t mask =
      (blendMode == LayerBlendMode::Unpremultiplied) ? 0xC0000000u : 0xFFFFFFFFu;
    for (int32_t y = 0; y < h; ++y) {
      const uint8_t* const row = srcData + (static_cast<size_t>(y) * srcRowPitch);
      int32_t rowFirst = -1;
      int32_t rowLast = -1;
      for (int32_t x = 0; x < w; ++x) {
        uint32_t p = 0u;
        std::memcpy(&p, row + (static_cast<size_t>(x) * 4u), 4u);
        if ((p & mask) != 0u) {
          if (rowFirst < 0) {
            rowFirst = x;
          }
          rowLast = x;
        }
      }
      if (rowFirst >= 0) {
        if (y < minY) {
          minY = y;
        }
        maxY = y;
        if (rowFirst < minX) {
          minX = rowFirst;
        }
        if (rowLast > maxX) {
          maxX = rowLast;
        }
      }
    }
  } else {
    // RGBA16F (8 bytes/pixel)
    const bool checkAlphaOnly = (blendMode == LayerBlendMode::Unpremultiplied);
    for (int32_t y = 0; y < h; ++y) {
      const uint8_t* const row = srcData + (static_cast<size_t>(y) * srcRowPitch);
      int32_t rowFirst = -1;
      int32_t rowLast = -1;
      for (int32_t x = 0; x < w; ++x) {
        uint16_t ch[4] {};
        std::memcpy(ch, row + (static_cast<size_t>(x) * 8u), 8u);
        const bool visible = checkAlphaOnly
          ? ((ch[3] & 0x7FFFu) != 0u)
          : (((ch[0] | ch[1] | ch[2] | ch[3]) & 0x7FFFu) != 0u);
        if (visible) {
          if (rowFirst < 0) {
            rowFirst = x;
          }
          rowLast = x;
        }
      }
      if (rowFirst >= 0) {
        if (y < minY) {
          minY = y;
        }
        maxY = y;
        if (rowFirst < minX) {
          minX = rowFirst;
        }
        if (rowLast > maxX) {
          maxX = rowLast;
        }
      }
    }
  }

  if (maxX < minX || maxY < minY) {
    out.mHasContent = false;
    return out;
  }

  // Pad by 1 texel on all sides for bilinear filter footprint.
  out.mHasContent = true;
  out.mMinX = (std::max)(0, minX - 1);
  out.mMinY = (std::max)(0, minY - 1);
  out.mMaxX = (std::min)(w - 1, maxX + 1);
  out.mMaxY = (std::min)(h - 1, maxY + 1);
  return out;
}

void OpenXRMirror::CompositeOverlayQuadBgra(
  uint8_t* const dstBgra,
  const uint32_t dstWidth,
  const uint32_t dstHeight,
  const uint8_t* const srcData,
  const uint32_t srcWidth,
  const uint32_t srcHeight,
  const uint32_t srcRowPitch,
  const QuadPixelFormat srcFormat,
  const std::span<const MirrorViewCamera> cameras,
  const OverlayQuad& quad,
  const OpaqueContentBounds* const opaqueBounds) noexcept {
  if (
    !dstBgra || !srcData || dstWidth == 0u || dstHeight == 0u
    || srcWidth == 0u || srcHeight == 0u || cameras.empty()) {
    return;
  }
  if (
    opaqueBounds && !opaqueBounds->mHasContent
    && quad.mBlendMode != LayerBlendMode::Opaque) {
    return;
  }

  struct ScreenVert {
    float px;
    float py;
    float invW;
    float uOverW;
    float vOverW;
  };

  constexpr float kNearPlaneZ = -0.02f;
  constexpr int32_t kSpanLen = 16;
  const int32_t fullW = static_cast<int32_t>(dstWidth);
  const int32_t fullH = static_cast<int32_t>(dstHeight);

  const int32_t subMinX = std::clamp(
    quad.mSubRect.offset.x, 0, static_cast<int32_t>(srcWidth) - 1);
  const int32_t subMinY = std::clamp(
    quad.mSubRect.offset.y, 0, static_cast<int32_t>(srcHeight) - 1);
  const int32_t subMaxX = std::clamp(
    (quad.mSubRect.extent.width > 0)
      ? (subMinX + quad.mSubRect.extent.width - 1)
      : (static_cast<int32_t>(srcWidth) - 1),
    subMinX,
    static_cast<int32_t>(srcWidth) - 1);
  const int32_t subMaxY = std::clamp(
    (quad.mSubRect.extent.height > 0)
      ? (subMinY + quad.mSubRect.extent.height - 1)
      : (static_cast<int32_t>(srcHeight) - 1),
    subMinY,
    static_cast<int32_t>(srcHeight) - 1);

  int32_t effMinX = subMinX;
  int32_t effMinY = subMinY;
  int32_t effMaxX = subMaxX;
  int32_t effMaxY = subMaxY;
  const bool hasOpaqueCull =
    (opaqueBounds != nullptr && quad.mBlendMode != LayerBlendMode::Opaque);
  if (hasOpaqueCull) {
    effMinX = (std::max)(subMinX, opaqueBounds->mMinX);
    effMinY = (std::max)(subMinY, opaqueBounds->mMinY);
    effMaxX = (std::min)(subMaxX, opaqueBounds->mMaxX);
    effMaxY = (std::min)(subMaxY, opaqueBounds->mMaxY);
    if (effMaxX < effMinX || effMaxY < effMinY) {
      return;
    }
  }
  const float effMinXf = static_cast<float>(effMinX) - 1.0f;
  const float effMaxXf = static_cast<float>(effMaxX) + 1.0f;
  const float effMinYf = static_cast<float>(effMinY) - 1.0f;
  const float effMaxYf = static_cast<float>(effMaxY) + 1.0f;

  const float srcWf = static_cast<float>(srcWidth);
  const float srcHf = static_cast<float>(srcHeight);
  const auto div255 = [](const uint32_t val) noexcept -> uint32_t {
    const uint32_t t = val + 128u;
    return (t + (t >> 8)) >> 8;
  };

  for (const auto& cam : cameras) {
    const int32_t vpX0 = std::clamp(cam.mViewportX0, 0, fullW);
    const int32_t vpY0 = std::clamp(cam.mViewportY0, 0, fullH);
    const int32_t vpX1 = std::clamp(cam.mViewportX1, vpX0, fullW);
    const int32_t vpY1 = std::clamp(cam.mViewportY1, vpY0, fullH);
    if (vpX1 <= vpX0 || vpY1 <= vpY0) {
      continue;
    }

    const float tanW = (std::max)(1e-4f, cam.mTanRight - cam.mTanLeft);
    const float tanH = (std::max)(1e-4f, cam.mTanTop - cam.mTanBottom);
    const float vpW = static_cast<float>(vpX1 - vpX0);
    const float vpH = static_cast<float>(vpY1 - vpY0);

    std::array<QuadCornerCam, 4> corners {};
    if (!TransformQuadCornersToCameraSpace(
          quad, cam, srcWidth, srcHeight, corners)) {
      continue;
    }

    std::array<QuadCornerCam, 8> clipped {};
    size_t clipCount = 0;
    for (size_t i = 0; i < 4; ++i) {
      const auto& cur = corners[i];
      const auto& nxt = corners[(i + 1) % 4];
      const bool curIn = (cur.mZ <= kNearPlaneZ);
      const bool nxtIn = (nxt.mZ <= kNearPlaneZ);
      if (curIn && clipCount < clipped.size()) {
        clipped[clipCount++] = cur;
      }
      if (curIn != nxtIn && clipCount < clipped.size()) {
        const float dz = nxt.mZ - cur.mZ;
        const float t = (std::fabs(dz) > 1e-7f)
          ? std::clamp((kNearPlaneZ - cur.mZ) / dz, 0.0f, 1.0f)
          : 0.0f;
        clipped[clipCount++] = {
          .mX = cur.mX + (t * (nxt.mX - cur.mX)),
          .mY = cur.mY + (t * (nxt.mY - cur.mY)),
          .mZ = kNearPlaneZ,
          .mU = cur.mU + (t * (nxt.mU - cur.mU)),
          .mV = cur.mV + (t * (nxt.mV - cur.mV)),
        };
      }
    }
    if (clipCount < 3) {
      continue;
    }

    std::array<ScreenVert, 8> projVerts {};
    for (size_t i = 0; i < clipCount; ++i) {
      const float invW = 1.0f / (-clipped[i].mZ);
      const float tx = clipped[i].mX * invW;
      const float ty = clipped[i].mY * invW;
      projVerts[i] = {
        .px = static_cast<float>(vpX0) + (((tx - cam.mTanLeft) / tanW) * vpW),
        .py = static_cast<float>(vpY0) + (((cam.mTanTop - ty) / tanH) * vpH),
        .invW = invW,
        .uOverW = clipped[i].mU * invW,
        .vOverW = clipped[i].mV * invW,
      };
    }

    for (size_t ti = 1; ti + 1 < clipCount; ++ti) {
      const auto& v0 = projVerts[0];
      const auto& v1 = projVerts[ti];
      const auto& v2 = projVerts[ti + 1];

      const float area = ((v1.px - v0.px) * (v2.py - v0.py))
        - ((v1.py - v0.py) * (v2.px - v0.px));
      if (std::fabs(area) < 1e-4f) {
        continue;
      }
      const float invArea = 1.0f / area;

      const int32_t minX = std::clamp(
        static_cast<int32_t>(std::floor((std::min)(v0.px, (std::min)(v1.px, v2.px)))),
        vpX0,
        vpX1);
      const int32_t maxX = std::clamp(
        static_cast<int32_t>(std::ceil((std::max)(v0.px, (std::max)(v1.px, v2.px)))),
        vpX0,
        vpX1);
      const int32_t minY = std::clamp(
        static_cast<int32_t>(std::floor((std::min)(v0.py, (std::min)(v1.py, v2.py)))),
        vpY0,
        vpY1);
      const int32_t maxY = std::clamp(
        static_cast<int32_t>(std::ceil((std::max)(v0.py, (std::max)(v1.py, v2.py)))),
        vpY0,
        vpY1);
      if (maxX <= minX || maxY <= minY) {
        continue;
      }

      const float dw0dx = (v1.py - v2.py) * invArea;
      const float dw0dy = (v2.px - v1.px) * invArea;
      const float dw1dx = (v2.py - v0.py) * invArea;
      const float dw1dy = (v0.px - v2.px) * invArea;
      const float dw2dx = -(dw0dx + dw1dx);

      const float dInvWdx = (dw0dx * v0.invW) + (dw1dx * v1.invW) + (dw2dx * v2.invW);
      const float dUowDx = (dw0dx * v0.uOverW) + (dw1dx * v1.uOverW) + (dw2dx * v2.uOverW);
      const float dVowDx = (dw0dx * v0.vOverW) + (dw1dx * v1.vOverW) + (dw2dx * v2.vOverW);

      const float startFx = static_cast<float>(minX) + 0.5f;
      const float startFy = static_cast<float>(minY) + 0.5f;
      float rowW0 =
        (((v1.px - startFx) * (v2.py - startFy)) - ((v1.py - startFy) * (v2.px - startFx)))
        * invArea;
      float rowW1 =
        (((v2.px - startFx) * (v0.py - startFy)) - ((v2.py - startFy) * (v0.px - startFx)))
        * invArea;

      const bool isBgra8 = (srcFormat == QuadPixelFormat::BGRA8);
      const bool isRgba8 = (srcFormat == QuadPixelFormat::RGBA8);
      const bool fast8Bit = isBgra8 || isRgba8;
      const uint32_t chB = isBgra8 ? 0u : 2u;
      const uint32_t chR = isBgra8 ? 2u : 0u;
      const int32_t maxDx = maxX - minX - 1;

      for (int32_t py = minY; py < maxY; ++py, rowW0 += dw0dy, rowW1 += dw1dy) {
        // Analytical scanline X-span clipping: tighten [loDx, hiDx] from the 3 linear
        // barycentric edge inequalities so we never iterate outside the triangle.
        const float rowW2 = 1.0f - rowW0 - rowW1;
        int32_t loDx = 0;
        int32_t hiDx = maxDx;
        bool rowVisible = true;
        const auto clipEdge = [&](const float wStart, const float dwdx) noexcept {
          constexpr float kEdgeEps = -1e-4f;
          if (dwdx > 1e-9f) {
            if (wStart < kEdgeEps) {
              const int32_t req = static_cast<int32_t>(std::ceil((kEdgeEps - wStart) / dwdx));
              if (req > loDx) {
                loDx = req;
              }
            }
          } else if (dwdx < -1e-9f) {
            const float limit = (kEdgeEps - wStart) / dwdx;
            if (limit < 0.0f) {
              rowVisible = false;
              return;
            }
            const int32_t limInt = static_cast<int32_t>(std::floor(limit));
            if (limInt < hiDx) {
              hiDx = limInt;
            }
          } else if (wStart < kEdgeEps) {
            rowVisible = false;
          }
        };
        clipEdge(rowW0, dw0dx);
        if (rowVisible && loDx <= hiDx) {
          clipEdge(rowW1, dw1dx);
        }
        if (rowVisible && loDx <= hiDx) {
          clipEdge(rowW2, dw2dx);
        }
        if (!rowVisible || loDx > hiDx) {
          continue;
        }

        const int32_t spanX0 = minX + loDx;
        const int32_t spanX1 = minX + hiDx + 1;
        uint8_t* const dstRow =
          dstBgra + (static_cast<size_t>(py) * dstWidth * 4u);

        const float loDxf = static_cast<float>(loDx);
        const float w0Start = rowW0 + (loDxf * dw0dx);
        const float w1Start = rowW1 + (loDxf * dw1dx);
        const float w2Start = 1.0f - w0Start - w1Start;

        float curInvW = (w0Start * v0.invW) + (w1Start * v1.invW) + (w2Start * v2.invW);
        float curUow = (w0Start * v0.uOverW) + (w1Start * v1.uOverW) + (w2Start * v2.uOverW);
        float curVow = (w0Start * v0.vOverW) + (w1Start * v1.vOverW) + (w2Start * v2.vOverW);

        // Perspective-correct 16-pixel span subdivision (eliminates ~94% of FP divides).
        int32_t px = spanX0;
        bool haveCurTex = false;
        float curTx = 0.0f;
        float curTy = 0.0f;

        while (px < spanX1) {
          const int32_t segLen = (std::min)(kSpanLen, spanX1 - px);
          const float segLenF = static_cast<float>(segLen);
          const float nextInvW = curInvW + (segLenF * dInvWdx);
          const float nextUow = curUow + (segLenF * dUowDx);
          const float nextVow = curVow + (segLenF * dVowDx);

          if (curInvW <= 1e-7f) {
            px += segLen;
            curInvW = nextInvW;
            curUow = nextUow;
            curVow = nextVow;
            haveCurTex = false;
            continue;
          }

          if (!haveCurTex) {
            const float r0 = 1.0f / curInvW;
            curTx = (curUow * r0 * srcWf) - 0.5f;
            curTy = (curVow * r0 * srcHf) - 0.5f;
            haveCurTex = true;
          }

          float endTx = curTx;
          float endTy = curTy;
          bool nextTexValid = false;
          if (segLen > 1) {
            if (nextInvW > 1e-7f) {
              const float rEnd = 1.0f / nextInvW;
              endTx = (nextUow * rEnd * srcWf) - 0.5f;
              endTy = (nextVow * rEnd * srcHf) - 0.5f;
              nextTexValid = true;
            } else {
              const float lastStep = static_cast<float>(segLen - 1);
              const float lastInvW = curInvW + (lastStep * dInvWdx);
              if (lastInvW > 1e-7f) {
                const float rLast = 1.0f / lastInvW;
                endTx = ((curUow + (lastStep * dUowDx)) * rLast * srcWf) - 0.5f;
                endTy = ((curVow + (lastStep * dVowDx)) * rLast * srcHf) - 0.5f;
              }
            }
          }

          // O(1) empty-HUD span rejection when both endpoints fall strictly outside
          // the same side of the texture's opaque content bounds.
          if (
            hasOpaqueCull
            && ((curTx < effMinXf && endTx < effMinXf)
                || (curTx > effMaxXf && endTx > effMaxXf)
                || (curTy < effMinYf && endTy < effMinYf)
                || (curTy > effMaxYf && endTy > effMaxYf))) {
            px += segLen;
            curInvW = nextInvW;
            curUow = nextUow;
            curVow = nextVow;
            curTx = endTx;
            curTy = endTy;
            haveCurTex = nextTexValid;
            continue;
          }

          const float invSeg = (segLen > 1)
            ? (1.0f / static_cast<float>(nextTexValid ? segLen : (segLen - 1)))
            : 0.0f;

          if (fast8Bit) {
            const float clampedStartTx = std::clamp(curTx, -16000.0f, 16000.0f);
            const float clampedStartTy = std::clamp(curTy, -16000.0f, 16000.0f);
            const float clampedEndTx = std::clamp(endTx, -16000.0f, 16000.0f);
            const float clampedEndTy = std::clamp(endTy, -16000.0f, 16000.0f);
            int32_t txFp = static_cast<int32_t>(clampedStartTx * 65536.0f);
            int32_t tyFp = static_cast<int32_t>(clampedStartTy * 65536.0f);
            const int32_t dtxFp =
              static_cast<int32_t>((clampedEndTx - clampedStartTx) * invSeg * 65536.0f);
            const int32_t dtyFp =
              static_cast<int32_t>((clampedEndTy - clampedStartTy) * invSeg * 65536.0f);

            const int32_t segEndPx = px + segLen;
            for (int32_t sPx = px; sPx < segEndPx; ++sPx, txFp += dtxFp, tyFp += dtyFp) {
              const int32_t ix = txFp >> 16;
              const int32_t iy = tyFp >> 16;
              const int32_t x0 = std::clamp(ix, subMinX, subMaxX);
              const int32_t y0 = std::clamp(iy, subMinY, subMaxY);
              const int32_t x1 = (std::min)(x0 + 1, subMaxX);
              const int32_t y1 = (std::min)(y0 + 1, subMaxY);

              const uint8_t* const r0 =
                srcData + (static_cast<size_t>(y0) * srcRowPitch);
              const uint8_t* const r1 =
                srcData + (static_cast<size_t>(y1) * srcRowPitch);
              const uint8_t* const p00 = r0 + (static_cast<size_t>(x0) * 4u);
              const uint8_t* const p10 = r0 + (static_cast<size_t>(x1) * 4u);
              const uint8_t* const p01 = r1 + (static_cast<size_t>(x0) * 4u);
              const uint8_t* const p11 = r1 + (static_cast<size_t>(x1) * 4u);

              if (quad.mBlendMode == LayerBlendMode::Unpremultiplied) {
                if ((p00[3] | p10[3] | p01[3] | p11[3]) == 0u) {
                  continue;
                }
              } else if (quad.mBlendMode == LayerBlendMode::Premultiplied) {
                uint32_t u00 = 0u, u10 = 0u, u01 = 0u, u11 = 0u;
                std::memcpy(&u00, p00, 4u);
                std::memcpy(&u10, p10, 4u);
                std::memcpy(&u01, p01, 4u);
                std::memcpy(&u11, p11, 4u);
                if ((u00 | u10 | u01 | u11) == 0u) {
                  continue;
                }
              }

              const uint32_t fx256 = (ix == x0)
                ? static_cast<uint32_t>((txFp >> 8) & 0xFF)
                : ((ix < subMinX) ? 0u : 256u);
              const uint32_t fy256 = (iy == y0)
                ? static_cast<uint32_t>((tyFp >> 8) & 0xFF)
                : ((iy < subMinY) ? 0u : 256u);
              const uint32_t ifx = 256u - fx256;
              const uint32_t ify = 256u - fy256;
              const uint32_t wa = ifx * ify;
              const uint32_t wb = fx256 * ify;
              const uint32_t wc = ifx * fy256;
              const uint32_t wd = fx256 * fy256;

              const uint32_t srcB =
                ((wa * p00[chB]) + (wb * p10[chB]) + (wc * p01[chB]) + (wd * p11[chB]) + 32768u)
                >> 16;
              const uint32_t srcG =
                ((wa * p00[1]) + (wb * p10[1]) + (wc * p01[1]) + (wd * p11[1]) + 32768u) >> 16;
              const uint32_t srcR =
                ((wa * p00[chR]) + (wb * p10[chR]) + (wc * p01[chR]) + (wd * p11[chR]) + 32768u)
                >> 16;

              uint8_t* const outPx = dstRow + (static_cast<size_t>(sPx) * 4u);
              if (quad.mBlendMode == LayerBlendMode::Opaque) {
                outPx[0] = static_cast<uint8_t>(srcB);
                outPx[1] = static_cast<uint8_t>(srcG);
                outPx[2] = static_cast<uint8_t>(srcR);
                outPx[3] = 255u;
                continue;
              }

              const uint32_t srcA =
                ((wa * p00[3]) + (wb * p10[3]) + (wc * p01[3]) + (wd * p11[3]) + 32768u) >> 16;
              const uint32_t invA = 255u - srcA;
              if (quad.mBlendMode == LayerBlendMode::Unpremultiplied) {
                if (srcA == 0u) {
                  continue;
                }
                if (srcA == 255u) {
                  outPx[0] = static_cast<uint8_t>(srcB);
                  outPx[1] = static_cast<uint8_t>(srcG);
                  outPx[2] = static_cast<uint8_t>(srcR);
                  outPx[3] = 255u;
                } else {
                  outPx[0] = static_cast<uint8_t>(
                    div255((srcB * srcA) + (static_cast<uint32_t>(outPx[0]) * invA)));
                  outPx[1] = static_cast<uint8_t>(
                    div255((srcG * srcA) + (static_cast<uint32_t>(outPx[1]) * invA)));
                  outPx[2] = static_cast<uint8_t>(
                    div255((srcR * srcA) + (static_cast<uint32_t>(outPx[2]) * invA)));
                  outPx[3] = 255u;
                }
              } else {
                if (srcA == 0u && srcB == 0u && srcG == 0u && srcR == 0u) {
                  continue;
                }
                if (srcA == 255u) {
                  outPx[0] = static_cast<uint8_t>(srcB);
                  outPx[1] = static_cast<uint8_t>(srcG);
                  outPx[2] = static_cast<uint8_t>(srcR);
                  outPx[3] = 255u;
                } else {
                  outPx[0] = static_cast<uint8_t>((std::min)(
                    255u, srcB + div255(static_cast<uint32_t>(outPx[0]) * invA)));
                  outPx[1] = static_cast<uint8_t>((std::min)(
                    255u, srcG + div255(static_cast<uint32_t>(outPx[1]) * invA)));
                  outPx[2] = static_cast<uint8_t>((std::min)(
                    255u, srcR + div255(static_cast<uint32_t>(outPx[2]) * invA)));
                  outPx[3] = 255u;
                }
              }
            }
          } else {
            float tx = curTx;
            float ty = curTy;
            const float dtx = (endTx - curTx) * invSeg;
            const float dty = (endTy - curTy) * invSeg;
            const int32_t segEndPx = px + segLen;
            for (int32_t sPx = px; sPx < segEndPx; ++sPx, tx += dtx, ty += dty) {
              int32_t ix = static_cast<int32_t>(tx);
              if (tx < static_cast<float>(ix)) {
                --ix;
              }
              int32_t iy = static_cast<int32_t>(ty);
              if (ty < static_cast<float>(iy)) {
                --iy;
              }
              const int32_t x0 = std::clamp(ix, subMinX, subMaxX);
              const int32_t y0 = std::clamp(iy, subMinY, subMaxY);
              const int32_t x1 = (std::min)(x0 + 1, subMaxX);
              const int32_t y1 = (std::min)(y0 + 1, subMaxY);

              const uint8_t* const r0 =
                srcData + (static_cast<size_t>(y0) * srcRowPitch);
              const uint8_t* const r1 =
                srcData + (static_cast<size_t>(y1) * srcRowPitch);

              const float fxFrac = std::clamp(tx - static_cast<float>(x0), 0.0f, 1.0f);
              const float fyFrac = std::clamp(ty - static_cast<float>(y0), 0.0f, 1.0f);

              float b00 = 0.0f, g00 = 0.0f, r00 = 0.0f, a00 = 0.0f;
              float b10 = 0.0f, g10 = 0.0f, r10 = 0.0f, a10 = 0.0f;
              float b01 = 0.0f, g01 = 0.0f, r01 = 0.0f, a01 = 0.0f;
              float b11 = 0.0f, g11 = 0.0f, r11 = 0.0f, a11 = 0.0f;
              SampleQuadTexel(r0, x0, srcFormat, b00, g00, r00, a00);
              SampleQuadTexel(r0, x1, srcFormat, b10, g10, r10, a10);
              SampleQuadTexel(r1, x0, srcFormat, b01, g01, r01, a01);
              SampleQuadTexel(r1, x1, srcFormat, b11, g11, r11, a11);

              const float wa = (1.0f - fxFrac) * (1.0f - fyFrac);
              const float wb = fxFrac * (1.0f - fyFrac);
              const float wc = (1.0f - fxFrac) * fyFrac;
              const float wd = fxFrac * fyFrac;

              const uint32_t srcB = static_cast<uint32_t>(std::clamp(
                static_cast<int32_t>(((wa * b00) + (wb * b10) + (wc * b01) + (wd * b11)) + 0.5f),
                0,
                255));
              const uint32_t srcG = static_cast<uint32_t>(std::clamp(
                static_cast<int32_t>(((wa * g00) + (wb * g10) + (wc * g01) + (wd * g11)) + 0.5f),
                0,
                255));
              const uint32_t srcR = static_cast<uint32_t>(std::clamp(
                static_cast<int32_t>(((wa * r00) + (wb * r10) + (wc * r01) + (wd * r11)) + 0.5f),
                0,
                255));

              uint8_t* const outPx = dstRow + (static_cast<size_t>(sPx) * 4u);
              if (quad.mBlendMode == LayerBlendMode::Opaque) {
                outPx[0] = static_cast<uint8_t>(srcB);
                outPx[1] = static_cast<uint8_t>(srcG);
                outPx[2] = static_cast<uint8_t>(srcR);
                outPx[3] = 255u;
                continue;
              }

              const uint32_t srcA = static_cast<uint32_t>(std::clamp(
                static_cast<int32_t>(((wa * a00) + (wb * a10) + (wc * a01) + (wd * a11)) + 0.5f),
                0,
                255));
              const uint32_t invA = 255u - srcA;
              if (quad.mBlendMode == LayerBlendMode::Unpremultiplied) {
                if (srcA == 0u) {
                  continue;
                }
                outPx[0] = static_cast<uint8_t>(
                  div255((srcB * srcA) + (static_cast<uint32_t>(outPx[0]) * invA)));
                outPx[1] = static_cast<uint8_t>(
                  div255((srcG * srcA) + (static_cast<uint32_t>(outPx[1]) * invA)));
                outPx[2] = static_cast<uint8_t>(
                  div255((srcR * srcA) + (static_cast<uint32_t>(outPx[2]) * invA)));
                outPx[3] = 255u;
              } else {
                if (srcA == 0u && srcB == 0u && srcG == 0u && srcR == 0u) {
                  continue;
                }
                outPx[0] = static_cast<uint8_t>((std::min)(
                  255u, srcB + div255(static_cast<uint32_t>(outPx[0]) * invA)));
                outPx[1] = static_cast<uint8_t>((std::min)(
                  255u, srcG + div255(static_cast<uint32_t>(outPx[1]) * invA)));
                outPx[2] = static_cast<uint8_t>((std::min)(
                  255u, srcR + div255(static_cast<uint32_t>(outPx[2]) * invA)));
                outPx[3] = 255u;
              }
            }
          }

          px += segLen;
          curInvW = nextInvW;
          curUow = nextUow;
          curVow = nextVow;
          curTx = endTx;
          curTy = endTy;
          haveCurTex = nextTexValid;
        }
      }
    }
  }
}

void OpenXRMirror::CompositeOverlayQuadsBgra(
  uint8_t* const dstBgra,
  const uint32_t dstWidth,
  const uint32_t dstHeight,
  const uint8_t* const overlayBgra,
  const uint32_t overlayWidth,
  const uint32_t overlayHeight,
  const uint32_t overlayRowPitch,
  const std::span<const MirrorViewCamera> cameras,
  const std::span<const OverlayQuad> quads) noexcept {
  for (const auto& quad : quads) {
    CompositeOverlayQuadBgra(
      dstBgra,
      dstWidth,
      dstHeight,
      overlayBgra,
      overlayWidth,
      overlayHeight,
      overlayRowPitch,
      QuadPixelFormat::BGRA8,
      cameras,
      quad);
  }
}

void OpenXRMirror::BlendOverlayImageBgra(
  uint8_t* const dstBgra,
  const uint8_t* const overlayBgra,
  const uint32_t width,
  const uint32_t height,
  const LayerBlendMode blendMode,
  const int32_t validX0,
  const int32_t validY0,
  const int32_t validX1,
  const int32_t validY1) noexcept {
  if (!dstBgra || !overlayBgra || width == 0u || height == 0u) {
    return;
  }
  const int32_t fullW = static_cast<int32_t>(width);
  const int32_t fullH = static_cast<int32_t>(height);
  const int32_t x0 = std::clamp(validX0, 0, fullW);
  const int32_t y0 = std::clamp(validY0, 0, fullH);
  const int32_t x1 = (validX1 < 0) ? fullW : std::clamp(validX1, x0, fullW);
  const int32_t y1 = (validY1 < 0) ? fullH : std::clamp(validY1, y0, fullH);
  if (x1 <= x0 || y1 <= y0) {
    return;
  }

  const auto div255Round = [](const uint32_t v) noexcept -> uint32_t {
    const uint32_t t = v + 128u;
    return (t + (t >> 8)) >> 8;
  };
  if (blendMode == LayerBlendMode::Opaque) {
    const size_t rowCopyBytes = static_cast<size_t>(x1 - x0) * 4u;
    for (int32_t y = y0; y < y1; ++y) {
      const size_t off =
        (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x0)) * 4u;
      std::memcpy(dstBgra + off, overlayBgra + off, rowCopyBytes);
    }
    return;
  }
  if (blendMode == LayerBlendMode::Unpremultiplied) {
    for (int32_t y = y0; y < y1; ++y) {
      const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
      int32_t x = x0;
      while (x < x1) {
        if (x + 1 < x1) {
          uint64_t pair = 0ull;
          std::memcpy(&pair, overlayBgra + rowBase + (static_cast<size_t>(x) * 4u), 8u);
          if ((pair & 0xFF000000FF000000ull) == 0ull) {
            x += 2;
            continue;
          }
        }
        const size_t off = rowBase + (static_cast<size_t>(x) * 4u);
        const uint32_t a = overlayBgra[off + 3];
        if (a != 0u) {
          if (a == 255u) {
            dstBgra[off + 0] = overlayBgra[off + 0];
            dstBgra[off + 1] = overlayBgra[off + 1];
            dstBgra[off + 2] = overlayBgra[off + 2];
            dstBgra[off + 3] = 255u;
          } else {
            const uint32_t invA = 255u - a;
            dstBgra[off + 0] = static_cast<uint8_t>(div255Round(
              (static_cast<uint32_t>(overlayBgra[off + 0]) * a)
              + (static_cast<uint32_t>(dstBgra[off + 0]) * invA)));
            dstBgra[off + 1] = static_cast<uint8_t>(div255Round(
              (static_cast<uint32_t>(overlayBgra[off + 1]) * a)
              + (static_cast<uint32_t>(dstBgra[off + 1]) * invA)));
            dstBgra[off + 2] = static_cast<uint8_t>(div255Round(
              (static_cast<uint32_t>(overlayBgra[off + 2]) * a)
              + (static_cast<uint32_t>(dstBgra[off + 2]) * invA)));
            dstBgra[off + 3] = 255u;
          }
        }
        ++x;
      }
    }
    return;
  }
  for (int32_t y = y0; y < y1; ++y) {
    const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
    int32_t x = x0;
    while (x < x1) {
      if (x + 1 < x1) {
        uint64_t pair = 0ull;
        std::memcpy(&pair, overlayBgra + rowBase + (static_cast<size_t>(x) * 4u), 8u);
        if (pair == 0ull) {
          x += 2;
          continue;
        }
      }
      const size_t off = rowBase + (static_cast<size_t>(x) * 4u);
      uint32_t px = 0u;
      std::memcpy(&px, overlayBgra + off, 4u);
      if (px != 0u) {
        const uint32_t sb = px & 0xFFu;
        const uint32_t sg = (px >> 8) & 0xFFu;
        const uint32_t sr = (px >> 16) & 0xFFu;
        const uint32_t a = px >> 24;
        const uint32_t invA = 255u - a;
        dstBgra[off + 0] = static_cast<uint8_t>((std::min)(
          255u, sb + div255Round(static_cast<uint32_t>(dstBgra[off + 0]) * invA)));
        dstBgra[off + 1] = static_cast<uint8_t>((std::min)(
          255u, sg + div255Round(static_cast<uint32_t>(dstBgra[off + 1]) * invA)));
        dstBgra[off + 2] = static_cast<uint8_t>((std::min)(
          255u, sr + div255Round(static_cast<uint32_t>(dstBgra[off + 2]) * invA)));
        dstBgra[off + 3] = 255u;
      }
      ++x;
    }
  }
}

VRMirrorTemporalWeights OpenXRMirror::ComputeTemporalWeights(
  const size_t availableFrameCount,
  const uint8_t temporalStrength,
  const bool smoothingEnabled) noexcept {
  if (!smoothingEnabled || temporalStrength == 0u || availableFrameCount <= 1u) {
    return {.mCurrentWeight = 1.0f, .mHistoryWeight = 0.0f};
  }
  const float alpha =
    std::clamp(static_cast<float>(temporalStrength) / 100.0f, 0.0f, 0.75f);
  const float currentWeight = 1.0f - alpha;
  const float historyWeight =
    alpha / static_cast<float>(availableFrameCount - 1u);
  return {
    .mCurrentWeight = currentWeight,
    .mHistoryWeight = historyWeight,
  };
}

void OpenXRMirror::PushAndBlendTemporalFrameTo(
  const std::span<const uint8_t> currentBgra,
  const uint32_t width,
  const uint32_t height,
  const uint8_t temporalStrength,
  const bool smoothingEnabled,
  uint8_t* const dstBgra) {
  const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
  const size_t byteCount = pixelCount * 4u;
  if (!dstBgra || byteCount == 0u || currentBgra.size() < byteCount) {
    return;
  }

  const auto copyOpaqueDirect = [](const uint8_t* const src, uint8_t* const dst, const size_t nPix) noexcept {
    for (size_t p = 0u; p < nPix; ++p) {
      uint32_t px = 0u;
      std::memcpy(&px, src + (p * 4u), 4u);
      px |= 0xFF000000u;
      std::memcpy(dst + (p * 4u), &px, 4u);
    }
  };

  if (!smoothingEnabled || temporalStrength == 0u) {
    mRingHead = 0u;
    mRingCount = 0u;
    copyOpaqueDirect(currentBgra.data(), dstBgra, pixelCount);
    return;
  }

  if (width != mLastFrameWidth || height != mLastFrameHeight) {
    mRingHead = 0u;
    mRingCount = 0u;
    mLastFrameWidth = width;
    mLastFrameHeight = height;
    for (auto& slot : mFrameRing) {
      slot.resize(byteCount);
    }
  }

  auto& writeSlot = mFrameRing[mRingHead];
  if (writeSlot.size() != byteCount) {
    writeSlot.resize(byteCount);
  }
  std::memcpy(writeSlot.data(), currentBgra.data(), byteCount);

  const size_t currentIdx = mRingHead;
  mRingHead = (mRingHead + 1u) % kTemporalRingCapacity;
  mRingCount = (std::min)(mRingCount + 1u, kTemporalRingCapacity);

  const auto weights =
    ComputeTemporalWeights(mRingCount, temporalStrength, smoothingEnabled);
  if (weights.mHistoryWeight <= 1e-5f || mRingCount <= 1u) {
    copyOpaqueDirect(currentBgra.data(), dstBgra, pixelCount);
    return;
  }

  const uint8_t* const curPtr = mFrameRing[currentIdx].data();
  const size_t histCount = mRingCount - 1u;
  const uint8_t* const hist0 =
    mFrameRing[(currentIdx + kTemporalRingCapacity - 1u) % kTemporalRingCapacity].data();
  const uint8_t* const hist1 = (histCount >= 2u)
    ? mFrameRing[(currentIdx + kTemporalRingCapacity - 2u) % kTemporalRingCapacity].data()
    : nullptr;

  // Branchless 32-bit SWAR pixel blend with exact weight sum == 256 (zero lane
  // overflow) and fused opaque 0xFF alpha directly into the destination buffer.
  if (hist1) {
    const uint32_t wHist = static_cast<uint32_t>(std::clamp(
      static_cast<int32_t>(std::lround(weights.mHistoryWeight * 256.0f)), 1, 127));
    const uint32_t wCur = 256u - (2u * wHist);
    for (size_t p = 0u; p < pixelCount; ++p) {
      const size_t off = p * 4u;
      uint32_t c = 0u, h0 = 0u, h1 = 0u;
      std::memcpy(&c, curPtr + off, 4u);
      std::memcpy(&h0, hist0 + off, 4u);
      std::memcpy(&h1, hist1 + off, 4u);
      const uint32_t rb =
        (((c & 0x00FF00FFu) * wCur)
         + (((h0 & 0x00FF00FFu) + (h1 & 0x00FF00FFu)) * wHist)
         + 0x00800080u) >> 8;
      const uint32_t g =
        ((((c >> 8) & 0xFFu) * wCur)
         + ((((h0 >> 8) & 0xFFu) + ((h1 >> 8) & 0xFFu)) * wHist)
         + 128u) >> 8;
      const uint32_t outPx = 0xFF000000u | (rb & 0x00FF00FFu) | ((g & 0xFFu) << 8);
      std::memcpy(dstBgra + off, &outPx, 4u);
    }
  } else {
    const uint32_t wHist = static_cast<uint32_t>(std::clamp(
      static_cast<int32_t>(std::lround(weights.mHistoryWeight * 256.0f)), 1, 255));
    const uint32_t wCur = 256u - wHist;
    for (size_t p = 0u; p < pixelCount; ++p) {
      const size_t off = p * 4u;
      uint32_t c = 0u, h0 = 0u;
      std::memcpy(&c, curPtr + off, 4u);
      std::memcpy(&h0, hist0 + off, 4u);
      const uint32_t rb =
        (((c & 0x00FF00FFu) * wCur) + ((h0 & 0x00FF00FFu) * wHist) + 0x00800080u) >> 8;
      const uint32_t g =
        ((((c >> 8) & 0xFFu) * wCur) + (((h0 >> 8) & 0xFFu) * wHist) + 128u) >> 8;
      const uint32_t outPx = 0xFF000000u | (rb & 0x00FF00FFu) | ((g & 0xFFu) << 8);
      std::memcpy(dstBgra + off, &outPx, 4u);
    }
  }
}

void OpenXRMirror::PushAndBlendTemporalFrame(
  const std::span<const uint8_t> currentBgra,
  const uint32_t width,
  const uint32_t height,
  const uint8_t temporalStrength,
  const bool smoothingEnabled,
  std::vector<uint8_t>& outBgra) {
  const size_t byteCount =
    static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
  if (byteCount == 0u || currentBgra.size() < byteCount) {
    outBgra.clear();
    return;
  }
  outBgra.resize(byteCount);
  this->PushAndBlendTemporalFrameTo(
    currentBgra, width, height, temporalStrength, smoothingEnabled, outBgra.data());
}

void OpenXRMirror::StepStabilizer(
  const VRKneeboard::Pose& rawHmdPose,
  const float dtSeconds,
  const uint8_t stabilizationStrength,
  const bool enabled) noexcept {
  const float dt = std::clamp(dtSeconds, 0.001f, 0.1f);
  if (!mStabilizerInitialized) {
    mStabilizedPose = rawHmdPose;
    mLastRawPose = rawHmdPose;
    mRawAngularSpeedDegS = 0.0f;
    mStabilizedAngularSpeedDegS = 0.0f;
    mStabilizerInitialized = true;
    return;
  }

  mRawAngularSpeedDegS =
    QuatAngleDeg(mLastRawPose.mOrientation, rawHmdPose.mOrientation) / dt;

  const float strength =
    enabled
    ? std::clamp(static_cast<float>(stabilizationStrength) / 100.0f, 0.0f, 0.75f)
    : 0.0f;
  if (strength <= 1e-4f) {
    mStabilizedPose = rawHmdPose;
    mStabilizedAngularSpeedDegS = mRawAngularSpeedDegS;
    mLastRawPose = rawHmdPose;
    return;
  }

  const float lambda = 26.0f * (1.0f - (strength * 0.90f));
  const float t = 1.0f - std::exp(-lambda * dt);

  VRKneeboard::Pose nextPose {};
  nextPose.mPosition = Vector3::Lerp(mStabilizedPose.mPosition, rawHmdPose.mPosition, t);
  nextPose.mOrientation =
    Quaternion::Slerp(mStabilizedPose.mOrientation, rawHmdPose.mOrientation, t);
  nextPose.mOrientation.Normalize();

  mStabilizedAngularSpeedDegS =
    QuatAngleDeg(mStabilizedPose.mOrientation, nextPose.mOrientation) / dt;
  mStabilizedPose = nextPose;
  mLastRawPose = rawHmdPose;
}

void OpenXRMirror::EnsurePublishThreadStarted() noexcept {
  if (mPublishThread.joinable()) {
    return;
  }
  try {
    mPublishStop = false;
    mPublishThread = std::thread([this]() noexcept { this->PublishWorkerLoop(); });
  } catch (...) {
  }
}

void OpenXRMirror::StopPublishThread() noexcept {
  {
    std::scoped_lock lock(mPublishMutex);
    mPublishStop = true;
    mPendingJob.mHasJob = false;
  }
  mPublishCv.notify_all();
  if (mPublishThread.joinable()) {
    try {
      mPublishThread.join();
    } catch (...) {
    }
  }
}

void OpenXRMirror::WriteHeaderMetadataLocked(
  const VRMirrorSettings& effectiveSettings,
  const VRKneeboard::Pose& stabilizedPose,
  const float rawAngularSpeedDegS,
  const float stabilizedAngularSpeedDegS,
  const VRMirrorGraphicsApi graphicsApi,
  const uint32_t outW,
  const uint32_t outH,
  const uint32_t sourceWidth,
  const uint32_t sourceHeight,
  const uint64_t leftSwapchain,
  const uint64_t rightSwapchain,
  const uint16_t overlayCount,
  const VRMirrorTemporalWeights& weights,
  const bool publishedPixels,
  const uint32_t activeSlot) noexcept {
  if (!mSharedBuffer) {
    return;
  }
  auto& hdr = mSharedBuffer->mHeader;
  hdr.mMagic = kVRMirrorSharedMagic;
  hdr.mVersion = kVRMirrorSharedVersion;
  VRMirrorWriteU32Atomic(&hdr.mGameProcessId, GetCurrentProcessId());
  if (publishedPixels || hdr.mHasPixelData == 0u) {
    hdr.mWidth = outW;
    hdr.mHeight = outH;
    hdr.mStrideBytes = outW * 4u;
  }
  hdr.mPixelFormat = kVRMirrorPixelFormatBGRA8;
  hdr.mEyeMode = static_cast<uint8_t>(effectiveSettings.mEyeMode);
  hdr.mSmoothingEnabled = effectiveSettings.mSmoothingEnabled ? 1u : 0u;
  hdr.mTemporalStrength = effectiveSettings.mTemporalStrength;
  hdr.mCameraStabilization = effectiveSettings.mCameraStabilization;
  hdr.mShowOverlays = effectiveSettings.mShowOverlays ? 1u : 0u;
  hdr.mIpdMm = effectiveSettings.mIpdMm;
  hdr.mCaptureGameAudio = effectiveSettings.mCaptureGameAudio ? 1u : 0u;
  hdr.mWindowAudioMonitor = effectiveSettings.mWindowAudioMonitor ? 1u : 0u;
  hdr.mGraphicsApi = static_cast<uint8_t>(graphicsApi);
  if (publishedPixels) {
    hdr.mHasPixelData = 1u;
  }
  hdr.mOverlayLayerCount = overlayCount;
  hdr.mSourceWidth = sourceWidth;
  hdr.mSourceHeight = sourceHeight;
  hdr.mLeftEyeSwapchain = leftSwapchain;
  hdr.mRightEyeSwapchain = rightSwapchain;
  hdr.mStabilizedPosePos[0] = stabilizedPose.mPosition.x;
  hdr.mStabilizedPosePos[1] = stabilizedPose.mPosition.y;
  hdr.mStabilizedPosePos[2] = stabilizedPose.mPosition.z;
  hdr.mStabilizedPoseQuat[0] = stabilizedPose.mOrientation.x;
  hdr.mStabilizedPoseQuat[1] = stabilizedPose.mOrientation.y;
  hdr.mStabilizedPoseQuat[2] = stabilizedPose.mOrientation.z;
  hdr.mStabilizedPoseQuat[3] = stabilizedPose.mOrientation.w;
  hdr.mRawAngularSpeedDegS = rawAngularSpeedDegS;
  hdr.mStabilizedAngularSpeedDegS = stabilizedAngularSpeedDegS;
  hdr.mCurrentFrameWeight = weights.mCurrentWeight;
  hdr.mHistoryFrameWeight = weights.mHistoryWeight;
  VRMirrorWriteU64Atomic(&hdr.mProducerTimestampMs, GetTickCount64());

  std::atomic_thread_fence(std::memory_order_release);
  if (publishedPixels) {
    VRMirrorWriteU32Atomic(&hdr.mActiveSlot, activeSlot);
    VRMirrorWriteU64Atomic(&hdr.mFrameSequence, ++mFrameSequence);
  }
}

void OpenXRMirror::PublishWorkerLoop() noexcept {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  PendingPublishJob localJob {};
  for (;;) {
    {
      std::unique_lock lock(mPublishMutex);
      mPublishCv.wait(lock, [this]() noexcept {
        return mPublishStop || mPendingJob.mHasJob;
      });
      if (mPublishStop) {
        break;
      }
      localJob.mPixels.swap(mPendingJob.mPixels);
      localJob.mWidth = mPendingJob.mWidth;
      localJob.mHeight = mPendingJob.mHeight;
      localJob.mSourceWidth = mPendingJob.mSourceWidth;
      localJob.mSourceHeight = mPendingJob.mSourceHeight;
      localJob.mLeftSwapchain = mPendingJob.mLeftSwapchain;
      localJob.mRightSwapchain = mPendingJob.mRightSwapchain;
      localJob.mOverlayCount = mPendingJob.mOverlayCount;
      localJob.mGraphicsApi = mPendingJob.mGraphicsApi;
      localJob.mEffectiveSettings = mPendingJob.mEffectiveSettings;
      localJob.mStabilizedPose = mPendingJob.mStabilizedPose;
      localJob.mRawAngularSpeedDegS = mPendingJob.mRawAngularSpeedDegS;
      localJob.mStabilizedAngularSpeedDegS = mPendingJob.mStabilizedAngularSpeedDegS;
      localJob.mHasJob = true;
      mPendingJob.mHasJob = false;
    }

    if (!mSharedBuffer) {
      continue;
    }
    const size_t expectedBytes =
      static_cast<size_t>(localJob.mWidth) * static_cast<size_t>(localJob.mHeight) * 4u;
    if (
      expectedBytes == 0u || localJob.mPixels.size() < expectedBytes
      || expectedBytes > kVRMirrorSlotBytes) {
      continue;
    }

    const uint32_t curActive =
      VRMirrorReadU32Atomic(&mSharedBuffer->mHeader.mActiveSlot) & 1u;
    const uint32_t writeSlot = curActive ^ 1u;
    bool publishedPixels = false;
    try {
      this->PushAndBlendTemporalFrameTo(
        std::span<const uint8_t>(localJob.mPixels.data(), expectedBytes),
        localJob.mWidth,
        localJob.mHeight,
        localJob.mEffectiveSettings.mTemporalStrength,
        localJob.mEffectiveSettings.mSmoothingEnabled,
        mSharedBuffer->mSlots[writeSlot]);
      publishedPixels = true;
    } catch (...) {
      publishedPixels = false;
    }

    const auto weights = ComputeTemporalWeights(
      (std::max)(mRingCount, size_t {1u}),
      localJob.mEffectiveSettings.mTemporalStrength,
      localJob.mEffectiveSettings.mSmoothingEnabled);

    std::scoped_lock shmLock(mShmWriteMutex);
    this->WriteHeaderMetadataLocked(
      localJob.mEffectiveSettings,
      localJob.mStabilizedPose,
      localJob.mRawAngularSpeedDegS,
      localJob.mStabilizedAngularSpeedDegS,
      localJob.mGraphicsApi,
      localJob.mWidth,
      localJob.mHeight,
      localJob.mSourceWidth,
      localJob.mSourceHeight,
      localJob.mLeftSwapchain,
      localJob.mRightSwapchain,
      localJob.mOverlayCount,
      weights,
      publishedPixels,
      writeSlot);
  }
}

void OpenXRMirror::PublishEndFrame(
  const XrFrameEndInfo* originalFrameEndInfo,
  const std::span<const XrCompositionLayerBaseHeader* const> composedLayers,
  const VRMirrorSettings& effectiveSettings,
  const VRKneeboard::Pose& rawHmdPose,
  const float dtSeconds,
  const VRMirrorGraphicsApi graphicsApi,
  const std::span<const uint8_t> capturedBgra,
  const uint32_t capturedWidth,
  const uint32_t capturedHeight,
  const uint32_t sourceWidth,
  const uint32_t sourceHeight) noexcept {
  if (!originalFrameEndInfo) {
    return;
  }

  this->EnsureSharedMemory();
  if (!mSharedBuffer) {
    return;
  }

  const uint64_t publishNowMs = GetTickCount64();
  if (
    capturedBgra.empty() && mLastHeaderPublishMs != 0u
    && (publishNowMs - mLastHeaderPublishMs) < 250u) {
    return;
  }
  mLastHeaderPublishMs = publishNowMs;

  this->StepStabilizer(
    rawHmdPose,
    dtSeconds,
    effectiveSettings.mCameraStabilization,
    effectiveSettings.mSmoothingEnabled);

  uint64_t leftSwapchain = 0;
  uint64_t rightSwapchain = 0;
  for (uint32_t i = 0; i < originalFrameEndInfo->layerCount; ++i) {
    const auto* layer = originalFrameEndInfo->layers[i];
    if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
      continue;
    }
    const auto* proj =
      reinterpret_cast<const XrCompositionLayerProjection*>(layer);
    if (proj->viewCount >= 1 && proj->views) {
      leftSwapchain = VRMirrorHandleToUInt64(proj->views[0].subImage.swapchain);
    }
    if (proj->viewCount >= 2 && proj->views) {
      rightSwapchain = VRMirrorHandleToUInt64(proj->views[1].subImage.swapchain);
    }
    break;
  }

  uint16_t overlayCount = 0;
  if (
    effectiveSettings.mShowOverlays
    && composedLayers.size() > originalFrameEndInfo->layerCount) {
    overlayCount = static_cast<uint16_t>(
      composedLayers.size() - originalFrameEndInfo->layerCount);
  }

  const uint32_t outW = (capturedWidth > 0u && capturedWidth <= kVRMirrorMaxWidth)
    ? capturedWidth
    : ((effectiveSettings.mResolution == VRMirrorResolution::HD720) ? 1280u : 1920u);
  const uint32_t outH = (capturedHeight > 0u && capturedHeight <= kVRMirrorMaxHeight)
    ? capturedHeight
    : ((effectiveSettings.mResolution == VRMirrorResolution::HD720) ? 720u : 1080u);
  const size_t expectedBytes = static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u;

  if (!capturedBgra.empty() && capturedBgra.size() >= expectedBytes && expectedBytes <= kVRMirrorSlotBytes) {
    // Offload ~33 MB temporal ring blending & SHM slot writing onto a below-normal
    // 1-slot drop-oldest background worker so xrEndFrame never stalls on CPU blending.
    try {
      mRenderStagingPixels.resize(expectedBytes);
      std::memcpy(mRenderStagingPixels.data(), capturedBgra.data(), expectedBytes);
      {
        std::scoped_lock lock(mPublishMutex);
        mPendingJob.mPixels.swap(mRenderStagingPixels);
        mPendingJob.mWidth = outW;
        mPendingJob.mHeight = outH;
        mPendingJob.mSourceWidth = sourceWidth;
        mPendingJob.mSourceHeight = sourceHeight;
        mPendingJob.mLeftSwapchain = leftSwapchain;
        mPendingJob.mRightSwapchain = rightSwapchain;
        mPendingJob.mOverlayCount = overlayCount;
        mPendingJob.mGraphicsApi = graphicsApi;
        mPendingJob.mEffectiveSettings = effectiveSettings;
        mPendingJob.mStabilizedPose = mStabilizedPose;
        mPendingJob.mRawAngularSpeedDegS = mRawAngularSpeedDegS;
        mPendingJob.mStabilizedAngularSpeedDegS = mStabilizedAngularSpeedDegS;
        mPendingJob.mHasJob = true;
      }
      this->EnsurePublishThreadStarted();
      mPublishCv.notify_one();
      return;
    } catch (...) {
    }
  }

  const auto weights = ComputeTemporalWeights(
    size_t {1u},
    effectiveSettings.mTemporalStrength,
    effectiveSettings.mSmoothingEnabled);

  std::scoped_lock shmLock(mShmWriteMutex);
  const uint32_t activeSlot =
    VRMirrorReadU32Atomic(&mSharedBuffer->mHeader.mActiveSlot) & 1u;
  this->WriteHeaderMetadataLocked(
    effectiveSettings,
    mStabilizedPose,
    mRawAngularSpeedDegS,
    mStabilizedAngularSpeedDegS,
    graphicsApi,
    outW,
    outH,
    sourceWidth,
    sourceHeight,
    leftSwapchain,
    rightSwapchain,
    overlayCount,
    weights,
    false,
    activeSlot);
}

}// namespace VDXROVR
