// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.

#include "OpenXRKneeboard.hpp"

#include "OpenXRD3D11Kneeboard.hpp"
#include "OpenXRD3D12Kneeboard.hpp"
#include "OpenXRGestureTracker.hpp"
#include "OpenXRMirror.hpp"
#include "OpenXRNext.hpp"
#include "OpenXRVulkanKneeboard.hpp"

#include <VDXROVR/Elevation.hpp>
#include <VDXROVR/SpriteAtlas.hpp>
#include <VDXROVR/StateMachine.hpp>

#include <VDXROVR/config.hpp>
#include <VDXROVR/dprint.hpp>
#include <VDXROVR/tracing.hpp>
#include <VDXROVR/version.hpp>

#include <shims/vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <loader_interfaces.h>

#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_VULKAN
#include <shims/openxr/openxr.h>

#include <wil/resource.h>

#include <openxr/openxr_platform.h>
#include <openxr/openxr_reflection.h>

namespace VDXROVR {

auto& Next() {
  static std::shared_ptr<OpenXRNext> it;
  return it;
}

namespace {
// TODO: these should all be part of the instance, and reset when a new instance
// is created

enum class VulkanXRStates {
  NoVKEnable2,
  VKEnable2Instance,
  VKEnable2InstanceAndDevice,
};

auto& VulkanXRState() {
  static StateMachine<
    VulkanXRStates,
    VulkanXRStates::NoVKEnable2,
    std::array {
      Transition {
        VulkanXRStates::NoVKEnable2,
        VulkanXRStates::VKEnable2Instance,
      },
      Transition {
        VulkanXRStates::VKEnable2Instance,
        VulkanXRStates::VKEnable2InstanceAndDevice,
      },
    }>
    state;
  return state;
}

bool gHaveXR_KHR_vulkan_enable2 {false};
bool gHaveXR_EXT_hand_tracking_data_source {false};
template <class T>
uint64_t XrHandleKey(const T& handle) noexcept {
#ifdef VDXROVR_32BIT_BUILD
  return handle.mRawValue;
#else
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
#endif
}

template <class T>
bool SameXrHandle(const T& a, const T& b) noexcept {
  return XrHandleKey(a) == XrHandleKey(b);
}

XrInstance gXRInstance {XR_NULL_HANDLE};
XrPath gLeftHandPath {XR_NULL_PATH};
XrPath gRightHandPath {XR_NULL_PATH};

XrActionSet gManipActionSet {XR_NULL_HANDLE};
XrAction gManipAimPoseAction {XR_NULL_HANDLE};
XrAction gManipGripPoseAction {XR_NULL_HANDLE};
XrAction gManipGripFloatAction {XR_NULL_HANDLE};
XrAction gManipGripBoolAction {XR_NULL_HANDLE};
XrAction gManipTriggerFloatAction {XR_NULL_HANDLE};
XrAction gManipSelectBoolAction {XR_NULL_HANDLE};
XrAction gManipSecondaryBoolAction {XR_NULL_HANDLE};
XrAction gManipMiddleBoolAction {XR_NULL_HANDLE};
XrAction gManipStickVec2Action {XR_NULL_HANDLE};
XrAction gManipTrackpadVec2Action {XR_NULL_HANDLE};
bool gAnySessionAttached {false};
bool gGameCreatedAnyActionSet {false};
uint32_t gMinGameActionSetPriority {0xFFFFFFFFu};
uint32_t gManipActionSetPriority {0u};
bool gManipActionsAttempted {false};

enum class ManipActionKind : uint8_t {
  None = 0,
  Grip = 1,
  Trigger = 2,
  Thumbstick = 3,
  Secondary = 4,
  Middle = 5,
};

struct PoseActionInfo {
  bool mHasLeft {false};
  bool mHasRight {false};
  int mScore {0};
  int mAimScore {0};
  bool mFromBinding {false};
};

struct ManipActionInfo {
  ManipActionKind mKind {ManipActionKind::None};
  bool mHasLeft {false};
  bool mHasRight {false};
  bool mFromBinding {false};
};

struct TrackedActionSpace {
  XrSession mSession {XR_NULL_HANDLE};
  uint64_t mActionKey {0};
  XrPath mSubactionPath {XR_NULL_PATH};
  XrSpace mSpace {XR_NULL_HANDLE};
  uint64_t mCreationOrder {0};
  std::chrono::steady_clock::time_point mLastLocatedActive {};
};

struct PassiveControllerSnapshot {
  bool mGripHeld {false};
  bool mTriggerHeld {false};
  bool mSecondaryHeld {false};
  bool mMiddleHeld {false};
  float mThumbstickY {0.0f};
  float mThumbstickX {0.0f};
};

struct ControllerActionCache {
  bool mGripHeld {false};
  bool mTriggerHeld {false};
  bool mSecondaryHeld {false};
  bool mMiddleHeld {false};
  float mThumbstickY {0.0f};
  float mThumbstickX {0.0f};
  std::chrono::steady_clock::time_point mLastActive {};
  std::unordered_set<uint64_t> mPressedGripActions;
  std::unordered_set<uint64_t> mPressedTriggerActions;
  std::unordered_set<uint64_t> mPressedSecondaryActions;
  std::unordered_set<uint64_t> mPressedMiddleActions;
};

struct AppHandSpace {
  XrSession mSession {XR_NULL_HANDLE};
  XrSpace mSpace {XR_NULL_HANDLE};
  int mScore {-1};
};

std::mutex gHandSpaceMutex;
std::unordered_map<uint64_t, PoseActionInfo> gPoseActions;
std::unordered_map<uint64_t, ManipActionInfo> gManipActions;
std::vector<TrackedActionSpace> gTrackedActionSpaces;
std::array<AppHandSpace, 2> gAppHandSpaces {};
std::array<AppHandSpace, 2> gAppAimSpaces {};
std::array<ControllerActionCache, 2> gControllerStates {};
std::unordered_set<XrPath> gGameSuggestedProfiles;
std::unordered_set<uint64_t> gAttachedSessions;
std::unordered_set<uint64_t> gManipAttachedSessions;
std::unordered_map<uint64_t, bool> gSyncedManipThisFrame;
std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>
  gLastGameSyncTime;
std::unordered_set<uint64_t> gManipSyncFallbackSessions;
uint64_t gNextActionSpaceOrder {0};

bool ContainsCaseInsensitive(
  std::string_view haystack,
  std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) {
    return false;
  }
  const auto it = std::search(
    haystack.begin(),
    haystack.end(),
    needle.begin(),
    needle.end(),
    [](char a, char b) {
      return std::tolower(static_cast<unsigned char>(a))
        == std::tolower(static_cast<unsigned char>(b));
    });
  return it != haystack.end();
}

void DestroyManipActions() {
  if (gManipActionSet && Next() && Next()->xrDestroyActionSet) {
    Next()->xrDestroyActionSet(gManipActionSet);
  }
  gManipActionSet = XR_NULL_HANDLE;
  gManipAimPoseAction = XR_NULL_HANDLE;
  gManipGripPoseAction = XR_NULL_HANDLE;
  gManipGripFloatAction = XR_NULL_HANDLE;
  gManipGripBoolAction = XR_NULL_HANDLE;
  gManipTriggerFloatAction = XR_NULL_HANDLE;
  gManipSelectBoolAction = XR_NULL_HANDLE;
  gManipSecondaryBoolAction = XR_NULL_HANDLE;
  gManipMiddleBoolAction = XR_NULL_HANDLE;
  gManipStickVec2Action = XR_NULL_HANDLE;
  gManipTrackpadVec2Action = XR_NULL_HANDLE;
  gAnySessionAttached = false;
  gGameCreatedAnyActionSet = false;
  gMinGameActionSetPriority = 0xFFFFFFFFu;
  gManipActionSetPriority = 0u;
  gManipActionsAttempted = false;
  gGameSuggestedProfiles.clear();
  gAttachedSessions.clear();
  gManipAttachedSessions.clear();
  gSyncedManipThisFrame.clear();
  gLastGameSyncTime.clear();
  gManipSyncFallbackSessions.clear();
  gNextActionSpaceOrder = 0;
}

void RecomputeAppSpacesLocked() {
  for (const auto& entry : gTrackedActionSpaces) {
    if (!entry.mSpace) {
      continue;
    }
    const auto it = gPoseActions.find(entry.mActionKey);
    if (it == gPoseActions.end()) {
      continue;
    }
    int handIdx = -1;
    if (gLeftHandPath != XR_NULL_PATH && entry.mSubactionPath == gLeftHandPath) {
      handIdx = 0;
    } else if (
      gRightHandPath != XR_NULL_PATH && entry.mSubactionPath == gRightHandPath) {
      handIdx = 1;
    } else if (it->second.mHasLeft && !it->second.mHasRight) {
      handIdx = 0;
    } else if (it->second.mHasRight && !it->second.mHasLeft) {
      handIdx = 1;
    }
    if (handIdx != 0 && handIdx != 1) {
      continue;
    }
    auto& handSlot = gAppHandSpaces[handIdx];
    if (!SameXrHandle(handSlot.mSession, entry.mSession) || it->second.mScore >= handSlot.mScore) {
      handSlot = {
        .mSession = entry.mSession,
        .mSpace = entry.mSpace,
        .mScore = it->second.mScore,
      };
    }
    auto& aimSlot = gAppAimSpaces[handIdx];
    if (!SameXrHandle(aimSlot.mSession, entry.mSession) || it->second.mAimScore >= aimSlot.mScore) {
      aimSlot = {
        .mSession = entry.mSession,
        .mSpace = entry.mSpace,
        .mScore = it->second.mAimScore,
      };
    }
  }
}

void SnoopGameSuggestedBindings(
  XrInstance instance,
  const XrInteractionProfileSuggestedBinding* suggestedBindings) {
  if (!suggestedBindings || !Next() || !Next()->xrPathToString) {
    return;
  }
  std::scoped_lock lock(gHandSpaceMutex);
  bool poseUpdated = false;
  for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
    const auto& sb = suggestedBindings->suggestedBindings[i];
    if (!sb.action || sb.binding == XR_NULL_PATH) {
      continue;
    }
    const uint64_t actKey = XrHandleKey(sb.action);
    if (
      SameXrHandle(sb.action, gManipAimPoseAction)
      || SameXrHandle(sb.action, gManipGripPoseAction)
      || SameXrHandle(sb.action, gManipGripFloatAction)
      || SameXrHandle(sb.action, gManipGripBoolAction)
      || SameXrHandle(sb.action, gManipTriggerFloatAction)
      || SameXrHandle(sb.action, gManipSelectBoolAction)
      || SameXrHandle(sb.action, gManipSecondaryBoolAction)
      || SameXrHandle(sb.action, gManipMiddleBoolAction)
      || SameXrHandle(sb.action, gManipStickVec2Action)
      || SameXrHandle(sb.action, gManipTrackpadVec2Action)) {
      continue;
    }
    char pathBuf[XR_MAX_PATH_LENGTH] {};
    uint32_t outLen = 0;
    if (
      XR_FAILED(Next()->xrPathToString(
        instance, sb.binding, static_cast<uint32_t>(sizeof(pathBuf)), &outLen, pathBuf))
      || outLen <= 1) {
      continue;
    }
    const std::string_view pathStr {pathBuf, outLen - 1};
    const bool isLeft = pathStr.starts_with("/user/hand/left/");
    const bool isRight = pathStr.starts_with("/user/hand/right/");
    if (!isLeft && !isRight) {
      continue;
    }
    if (
      pathStr.ends_with("/input/aim/pose")
      || pathStr.ends_with("/input/aim_pose")
      || pathStr.ends_with("/input/pinch_ext/pose")
      || pathStr.ends_with("/input/poke_ext/pose")) {
      auto& pInfo = gPoseActions[actKey];
      pInfo.mHasLeft = pInfo.mHasLeft || isLeft;
      pInfo.mHasRight = pInfo.mHasRight || isRight;
      pInfo.mAimScore = (std::max)(pInfo.mAimScore, 10);
      pInfo.mScore = (std::max)(pInfo.mScore, 2);
      pInfo.mFromBinding = true;
      poseUpdated = true;
    } else if (
      pathStr.ends_with("/input/grip/pose")
      || pathStr.ends_with("/input/grip_pose")) {
      auto& pInfo = gPoseActions[actKey];
      pInfo.mHasLeft = pInfo.mHasLeft || isLeft;
      pInfo.mHasRight = pInfo.mHasRight || isRight;
      pInfo.mScore = (std::max)(pInfo.mScore, 10);
      pInfo.mAimScore = (std::max)(pInfo.mAimScore, 3);
      pInfo.mFromBinding = true;
      poseUpdated = true;
    } else if (
      pathStr.ends_with("/input/trigger/value")
      || pathStr.ends_with("/input/trigger/click")
      || pathStr.ends_with("/input/trigger/force")
      || pathStr.ends_with("/input/trigger")
      || pathStr.ends_with("/input/select/click")
      || pathStr.ends_with("/input/pinch_ext/value")
      || pathStr.ends_with("/input/aim_activate_ext/value")) {
      auto& mInfo = gManipActions[actKey];
      mInfo.mKind = ManipActionKind::Trigger;
      mInfo.mHasLeft = mInfo.mHasLeft || isLeft;
      mInfo.mHasRight = mInfo.mHasRight || isRight;
      mInfo.mFromBinding = true;
    } else if (
      pathStr.ends_with("/input/squeeze/value")
      || pathStr.ends_with("/input/squeeze/click")
      || pathStr.ends_with("/input/squeeze/force")
      || pathStr.ends_with("/input/squeeze")
      || pathStr.ends_with("/input/grasp_ext/value")) {
      auto& mInfo = gManipActions[actKey];
      mInfo.mKind = ManipActionKind::Grip;
      mInfo.mHasLeft = mInfo.mHasLeft || isLeft;
      mInfo.mHasRight = mInfo.mHasRight || isRight;
      mInfo.mFromBinding = true;
    } else if (
      pathStr.ends_with("/input/y/click")
      || pathStr.ends_with("/input/b/click")) {
      auto& mInfo = gManipActions[actKey];
      mInfo.mKind = ManipActionKind::Secondary;
      mInfo.mHasLeft = mInfo.mHasLeft || isLeft;
      mInfo.mHasRight = mInfo.mHasRight || isRight;
      mInfo.mFromBinding = true;
    } else if (
      pathStr.ends_with("/input/thumbstick/click")
      || pathStr.ends_with("/input/trackpad/click")) {
      auto& mInfo = gManipActions[actKey];
      mInfo.mKind = ManipActionKind::Middle;
      mInfo.mHasLeft = mInfo.mHasLeft || isLeft;
      mInfo.mHasRight = mInfo.mHasRight || isRight;
      mInfo.mFromBinding = true;
    } else if (
      pathStr.ends_with("/input/thumbstick")
      || pathStr.ends_with("/input/trackpad")) {
      auto& mInfo = gManipActions[actKey];
      mInfo.mKind = ManipActionKind::Thumbstick;
      mInfo.mHasLeft = mInfo.mHasLeft || isLeft;
      mInfo.mHasRight = mInfo.mHasRight || isRight;
      mInfo.mFromBinding = true;
    } else if (
      pathStr.ends_with("/input/a/click")
      || pathStr.ends_with("/input/x/click")
      || pathStr.ends_with("/input/menu/click")
      || pathStr.ends_with("/input/system/click")
      || pathStr.ends_with("/touch")) {
      if (const auto it = gManipActions.find(actKey);
          it != gManipActions.end() && !it->second.mFromBinding) {
        gManipActions.erase(it);
      }
    }
  }
  if (poseUpdated) {
    RecomputeAppSpacesLocked();
  }
}

void EnsureManipActionsCreated(XrInstance instance) {
  if (
    !instance || !Next() || !Next()->xrCreateActionSet || !Next()->xrCreateAction
    || !Next()->xrStringToPath) {
    return;
  }
  if (gXRInstance && !SameXrHandle(instance, gXRInstance)) {
    return;
  }
  if (gLeftHandPath == XR_NULL_PATH || gRightHandPath == XR_NULL_PATH) {
    return;
  }
  uint32_t chosenPriority = 0u;
  {
    std::scoped_lock lock(gHandSpaceMutex);
    if (gManipActionSet || gManipActionsAttempted || gAnySessionAttached) {
      return;
    }
    gManipActionsAttempted = true;
    // Match the lowest game ActionSet priority (never higher!) so equal-priority
    // sets receive input together under OpenXR 1.0 Section 11.4 without ever
    // suppressing game controls.
    chosenPriority = gGameCreatedAnyActionSet ? gMinGameActionSetPriority : 0u;
  }
  XrActionSetCreateInfo setInfo {
    .type = XR_TYPE_ACTION_SET_CREATE_INFO,
    .next = nullptr,
    .priority = chosenPriority,
  };
  strncpy_s(setInfo.actionSetName, "vdxrovr_manip", _TRUNCATE);
  strncpy_s(
    setInfo.localizedActionSetName, "VDXROVR Manipulation", _TRUNCATE);
  XrActionSet createdSet {XR_NULL_HANDLE};
  if (XR_FAILED(Next()->xrCreateActionSet(instance, &setInfo, &createdSet))) {
    return;
  }

  const std::array<XrPath, 2> handPaths {gLeftHandPath, gRightHandPath};
  const auto createAct = [&](
                           const char* name,
                           const char* locName,
                           XrActionType type,
                           XrAction& out) -> bool {
    XrActionCreateInfo ci {
      .type = XR_TYPE_ACTION_CREATE_INFO,
      .next = nullptr,
      .actionType = type,
      .countSubactionPaths = static_cast<uint32_t>(handPaths.size()),
      .subactionPaths = handPaths.data(),
    };
    strncpy_s(ci.actionName, name, _TRUNCATE);
    strncpy_s(ci.localizedActionName, locName, _TRUNCATE);
    return XR_SUCCEEDED(Next()->xrCreateAction(createdSet, &ci, &out));
  };

  XrAction aimPose {XR_NULL_HANDLE};
  XrAction gripPose {XR_NULL_HANDLE};
  XrAction gripFloat {XR_NULL_HANDLE};
  XrAction gripBool {XR_NULL_HANDLE};
  XrAction triggerFloat {XR_NULL_HANDLE};
  XrAction selectBool {XR_NULL_HANDLE};
  XrAction secondaryBool {XR_NULL_HANDLE};
  XrAction middleBool {XR_NULL_HANDLE};
  XrAction stickVec2 {XR_NULL_HANDLE};
  XrAction trackpadVec2 {XR_NULL_HANDLE};

  const bool ok =
    createAct(
      "vdxrovr_aim_pose",
      "VDXROVR Aim Pose",
      XR_ACTION_TYPE_POSE_INPUT,
      aimPose)
    && createAct(
      "vdxrovr_grip_pose",
      "VDXROVR Grip Pose",
      XR_ACTION_TYPE_POSE_INPUT,
      gripPose)
    && createAct(
      "vdxrovr_grip_value",
      "VDXROVR Grip Value",
      XR_ACTION_TYPE_FLOAT_INPUT,
      gripFloat)
    && createAct(
      "vdxrovr_grip_click",
      "VDXROVR Grip Click",
      XR_ACTION_TYPE_BOOLEAN_INPUT,
      gripBool)
    && createAct(
      "vdxrovr_trigger_value",
      "VDXROVR Trigger Value",
      XR_ACTION_TYPE_FLOAT_INPUT,
      triggerFloat)
    && createAct(
      "vdxrovr_select_click",
      "VDXROVR Select Click",
      XR_ACTION_TYPE_BOOLEAN_INPUT,
      selectBool)
    && createAct(
      "vdxrovr_secondary_click",
      "VDXROVR Secondary Click",
      XR_ACTION_TYPE_BOOLEAN_INPUT,
      secondaryBool)
    && createAct(
      "vdxrovr_middle_click",
      "VDXROVR Middle Click",
      XR_ACTION_TYPE_BOOLEAN_INPUT,
      middleBool)
    && createAct(
      "vdxrovr_thumbstick",
      "VDXROVR Thumbstick",
      XR_ACTION_TYPE_VECTOR2F_INPUT,
      stickVec2)
    && createAct(
      "vdxrovr_trackpad",
      "VDXROVR Trackpad",
      XR_ACTION_TYPE_VECTOR2F_INPUT,
      trackpadVec2);
  if (!ok) {
    dprint.Warning("Failed creating VDXROVR manipulation actions");
    if (createdSet && Next() && Next()->xrDestroyActionSet) {
      Next()->xrDestroyActionSet(createdSet);
    }
    return;
  }
  {
    std::scoped_lock lock(gHandSpaceMutex);
    gManipActionSet = createdSet;
    gManipAimPoseAction = aimPose;
    gManipGripPoseAction = gripPose;
    gManipGripFloatAction = gripFloat;
    gManipGripBoolAction = gripBool;
    gManipTriggerFloatAction = triggerFloat;
    gManipSelectBoolAction = selectBool;
    gManipSecondaryBoolAction = secondaryBool;
    gManipMiddleBoolAction = middleBool;
    gManipStickVec2Action = stickVec2;
    gManipTrackpadVec2Action = trackpadVec2;
    gManipActionSetPriority = chosenPriority;
  }
  dprint(
    "Created VDXROVR OpenXR manipulation ActionSet (priority={})",
    chosenPriority);
}

std::vector<XrActionSuggestedBinding> GetManipBindingsForProfileStr(
  XrInstance instance,
  std::string_view profileName) {
  if (!gManipActionSet || !Next() || !Next()->xrStringToPath) {
    return {};
  }
  std::vector<XrActionSuggestedBinding> out;
  const auto addBinding = [&](XrAction act, const char* pathStr) {
    if (!act) {
      return;
    }
    XrPath p {XR_NULL_PATH};
    if (
      XR_SUCCEEDED(Next()->xrStringToPath(instance, pathStr, &p))
      && p != XR_NULL_PATH) {
      out.push_back({act, p});
    }
  };

  if (
    profileName == "/interaction_profiles/oculus/touch_controller"
    || profileName == "/interaction_profiles/facebook/touch_controller_pro"
    || profileName == "/interaction_profiles/meta/touch_pro_controller"
    || profileName == "/interaction_profiles/meta/touch_plus_controller"
    || profileName == "/interaction_profiles/meta/touch_controller_plus"
    || profileName == "/interaction_profiles/hp/mixed_reality_controller"
    || profileName == "/interaction_profiles/bytedance/pico_neo3_controller"
    || profileName == "/interaction_profiles/bytedance/pico4_controller"
    || profileName == "/interaction_profiles/bytedance/pico4s_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipGripFloatAction, "/user/hand/left/input/squeeze/value");
    addBinding(gManipGripFloatAction, "/user/hand/right/input/squeeze/value");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/trigger/value");
    addBinding(
      gManipTriggerFloatAction, "/user/hand/right/input/trigger/value");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/y/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/b/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/left/input/thumbstick/click");
    addBinding(
      gManipMiddleBoolAction, "/user/hand/right/input/thumbstick/click");
    addBinding(gManipStickVec2Action, "/user/hand/left/input/thumbstick");
    addBinding(gManipStickVec2Action, "/user/hand/right/input/thumbstick");
  } else if (profileName == "/interaction_profiles/ext/hand_interaction_ext") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/pinch_ext/value");
    addBinding(gManipTriggerFloatAction, "/user/hand/right/input/pinch_ext/value");
    addBinding(gManipGripFloatAction, "/user/hand/left/input/grasp_ext/value");
    addBinding(gManipGripFloatAction, "/user/hand/right/input/grasp_ext/value");
  } else if (profileName == "/interaction_profiles/valve/index_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipGripFloatAction, "/user/hand/left/input/squeeze/value");
    addBinding(gManipGripFloatAction, "/user/hand/right/input/squeeze/value");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/trigger/value");
    addBinding(
      gManipTriggerFloatAction, "/user/hand/right/input/trigger/value");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/b/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/b/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/left/input/thumbstick/click");
    addBinding(
      gManipMiddleBoolAction, "/user/hand/right/input/thumbstick/click");
    addBinding(gManipStickVec2Action, "/user/hand/left/input/thumbstick");
    addBinding(gManipStickVec2Action, "/user/hand/right/input/thumbstick");
  } else if (
    profileName == "/interaction_profiles/microsoft/motion_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipGripBoolAction, "/user/hand/left/input/squeeze/click");
    addBinding(gManipGripBoolAction, "/user/hand/right/input/squeeze/click");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/trigger/value");
    addBinding(
      gManipTriggerFloatAction, "/user/hand/right/input/trigger/value");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/menu/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/menu/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/left/input/thumbstick/click");
    addBinding(
      gManipMiddleBoolAction, "/user/hand/right/input/thumbstick/click");
    addBinding(gManipStickVec2Action, "/user/hand/left/input/thumbstick");
    addBinding(gManipStickVec2Action, "/user/hand/right/input/thumbstick");
  } else if (profileName == "/interaction_profiles/htc/vive_cosmos_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipGripBoolAction, "/user/hand/left/input/squeeze/click");
    addBinding(gManipGripBoolAction, "/user/hand/right/input/squeeze/click");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/trigger/value");
    addBinding(
      gManipTriggerFloatAction, "/user/hand/right/input/trigger/value");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/y/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/b/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/left/input/thumbstick/click");
    addBinding(
      gManipMiddleBoolAction, "/user/hand/right/input/thumbstick/click");
    addBinding(gManipStickVec2Action, "/user/hand/left/input/thumbstick");
    addBinding(gManipStickVec2Action, "/user/hand/right/input/thumbstick");
  } else if (profileName == "/interaction_profiles/htc/vive_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipGripBoolAction, "/user/hand/left/input/squeeze/click");
    addBinding(gManipGripBoolAction, "/user/hand/right/input/squeeze/click");
    addBinding(gManipTriggerFloatAction, "/user/hand/left/input/trigger/value");
    addBinding(
      gManipTriggerFloatAction, "/user/hand/right/input/trigger/value");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/menu/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/menu/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/left/input/trackpad/click");
    addBinding(gManipMiddleBoolAction, "/user/hand/right/input/trackpad/click");
    addBinding(gManipTrackpadVec2Action, "/user/hand/left/input/trackpad");
    addBinding(gManipTrackpadVec2Action, "/user/hand/right/input/trackpad");
  } else if (profileName == "/interaction_profiles/khr/simple_controller") {
    addBinding(gManipAimPoseAction, "/user/hand/left/input/aim/pose");
    addBinding(gManipAimPoseAction, "/user/hand/right/input/aim/pose");
    addBinding(gManipGripPoseAction, "/user/hand/left/input/grip/pose");
    addBinding(gManipGripPoseAction, "/user/hand/right/input/grip/pose");
    addBinding(gManipSelectBoolAction, "/user/hand/left/input/select/click");
    addBinding(gManipSelectBoolAction, "/user/hand/right/input/select/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/left/input/menu/click");
    addBinding(gManipSecondaryBoolAction, "/user/hand/right/input/menu/click");
  }
  return out;
}

constexpr std::array<const char*, 10> kCoreProfiles {
  "/interaction_profiles/oculus/touch_controller",
  "/interaction_profiles/meta/touch_plus_controller",
  "/interaction_profiles/facebook/touch_controller_pro",
  "/interaction_profiles/bytedance/pico4_controller",
  "/interaction_profiles/bytedance/pico_neo3_controller",
  "/interaction_profiles/valve/index_controller",
  "/interaction_profiles/microsoft/motion_controller",
  "/interaction_profiles/htc/vive_controller",
  "/interaction_profiles/ext/hand_interaction_ext",
  "/interaction_profiles/khr/simple_controller",
};

std::vector<XrActionSuggestedBinding> FilterCoreManipBindings(
  const std::vector<XrActionSuggestedBinding>& allBindings,
  const bool minimalOnly) {
  std::vector<XrActionSuggestedBinding> filtered;
  filtered.reserve(allBindings.size());
  for (const auto& b : allBindings) {
    const bool isMinimal =
      SameXrHandle(b.action, gManipAimPoseAction)
      || SameXrHandle(b.action, gManipGripPoseAction)
      || SameXrHandle(b.action, gManipTriggerFloatAction)
      || SameXrHandle(b.action, gManipSelectBoolAction);
    const bool isCore = isMinimal
      || SameXrHandle(b.action, gManipGripFloatAction)
      || SameXrHandle(b.action, gManipGripBoolAction);
    if (minimalOnly ? isMinimal : isCore) {
      filtered.push_back(b);
    }
  }
  return filtered;
}

std::vector<XrActionSuggestedBinding> MirrorGameBindingsForManip(
  XrInstance instance,
  const XrInteractionProfileSuggestedBinding* suggestedBindings) {
  std::vector<XrActionSuggestedBinding> mirrored;
  if (!suggestedBindings || !gManipActionSet || !Next() || !Next()->xrPathToString) {
    return mirrored;
  }
  std::unordered_set<XrPath> seenPaths;
  for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
    const XrPath p = suggestedBindings->suggestedBindings[i].binding;
    if (p == XR_NULL_PATH || seenPaths.contains(p)) {
      continue;
    }
    char pathBuf[XR_MAX_PATH_LENGTH] {};
    uint32_t outLen = 0;
    if (
      XR_FAILED(Next()->xrPathToString(
        instance, p, static_cast<uint32_t>(sizeof(pathBuf)), &outLen, pathBuf))
      || outLen <= 1) {
      continue;
    }
    const std::string_view pathStr {pathBuf, outLen - 1};
    if (
      !pathStr.starts_with("/user/hand/left/")
      && !pathStr.starts_with("/user/hand/right/")) {
      continue;
    }
    XrAction targetAct {XR_NULL_HANDLE};
    if (
      pathStr.ends_with("/input/aim/pose")
      || pathStr.ends_with("/input/aim_pose")) {
      targetAct = gManipAimPoseAction;
    } else if (
      pathStr.ends_with("/input/grip/pose")
      || pathStr.ends_with("/input/grip_pose")) {
      targetAct = gManipGripPoseAction;
    } else if (
      pathStr.ends_with("/input/trigger/value")
      || pathStr.ends_with("/input/trigger/force")
      || pathStr.ends_with("/input/trigger")
      || pathStr.ends_with("/input/pinch_ext/value")
      || pathStr.ends_with("/input/aim_activate_ext/value")) {
      targetAct = gManipTriggerFloatAction;
    } else if (
      pathStr.ends_with("/input/select/click")
      || pathStr.ends_with("/input/trigger/click")) {
      targetAct = gManipSelectBoolAction;
    } else if (
      pathStr.ends_with("/input/squeeze/value")
      || pathStr.ends_with("/input/squeeze/force")
      || pathStr.ends_with("/input/squeeze")
      || pathStr.ends_with("/input/grasp_ext/value")) {
      targetAct = gManipGripFloatAction;
    } else if (pathStr.ends_with("/input/squeeze/click")) {
      targetAct = gManipGripBoolAction;
    } else if (
      pathStr.ends_with("/input/y/click") || pathStr.ends_with("/input/b/click")) {
      targetAct = gManipSecondaryBoolAction;
    } else if (
      pathStr.ends_with("/input/thumbstick/click")
      || pathStr.ends_with("/input/trackpad/click")) {
      targetAct = gManipMiddleBoolAction;
    } else if (pathStr.ends_with("/input/thumbstick")) {
      targetAct = gManipStickVec2Action;
    } else if (pathStr.ends_with("/input/trackpad")) {
      targetAct = gManipTrackpadVec2Action;
    }
    if (targetAct) {
      seenPaths.insert(p);
      mirrored.push_back({targetAct, p});
    }
  }
  return mirrored;
}

std::vector<XrActionSuggestedBinding> GetManipBindingsForProfilePath(
  XrInstance instance,
  XrPath profile) {
  if (!Next()) {
    return {};
  }
  if (Next()->xrPathToString && profile != XR_NULL_PATH) {
    char buf[XR_MAX_PATH_LENGTH] {};
    uint32_t outLen = 0;
    if (
      XR_SUCCEEDED(Next()->xrPathToString(
        instance, profile, static_cast<uint32_t>(sizeof(buf)), &outLen, buf))
      && outLen > 1) {
      const auto bindings = GetManipBindingsForProfileStr(
        instance, std::string_view {buf, outLen - 1});
      if (!bindings.empty()) {
        return bindings;
      }
    }
  }
  if (!Next()->xrStringToPath) {
    return {};
  }
  for (const char* name : kCoreProfiles) {
    XrPath p {XR_NULL_PATH};
    if (
      XR_SUCCEEDED(Next()->xrStringToPath(instance, name, &p)) && p == profile) {
      return GetManipBindingsForProfileStr(instance, name);
    }
  }
  return {};
}

void SuggestMissingManipBindings(XrInstance instance) {
  if (
    !instance || !gManipActionSet || !Next() || !Next()->xrStringToPath
    || !Next()->xrSuggestInteractionProfileBindings) {
    return;
  }
  bool alreadyAttached = false;
  std::unordered_set<XrPath> suggestedCopy;
  {
    std::scoped_lock lock(gHandSpaceMutex);
    alreadyAttached = gAnySessionAttached;
    suggestedCopy = gGameSuggestedProfiles;
  }
  if (alreadyAttached) {
    return;
  }
  for (const char* profileName : kCoreProfiles) {
    XrPath profilePath {XR_NULL_PATH};
    if (
      XR_FAILED(Next()->xrStringToPath(instance, profileName, &profilePath))
      || profilePath == XR_NULL_PATH) {
      continue;
    }
    if (suggestedCopy.contains(profilePath)) {
      continue;
    }
    const auto bindings = GetManipBindingsForProfileStr(instance, profileName);
    if (bindings.empty()) {
      continue;
    }
    XrInteractionProfileSuggestedBinding info {
      .type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING,
      .next = nullptr,
      .interactionProfile = profilePath,
      .countSuggestedBindings = static_cast<uint32_t>(bindings.size()),
      .suggestedBindings = bindings.data(),
    };
    auto res =
      Next()->xrSuggestInteractionProfileBindings(instance, &info);
    if (XR_FAILED(res)) {
      const auto coreOnly = FilterCoreManipBindings(bindings, false);
      if (!coreOnly.empty() && coreOnly.size() < bindings.size()) {
        XrInteractionProfileSuggestedBinding coreInfo {
          .type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING,
          .next = nullptr,
          .interactionProfile = profilePath,
          .countSuggestedBindings = static_cast<uint32_t>(coreOnly.size()),
          .suggestedBindings = coreOnly.data(),
        };
        res = Next()->xrSuggestInteractionProfileBindings(instance, &coreInfo);
      }
    }
    if (XR_FAILED(res)) {
      dprint.Warning(
        "xrSuggestInteractionProfileBindings({}) returned {}",
        profileName,
        static_cast<int>(res));
    }
  }
}
}// namespace

static constexpr XrPosef XR_POSEF_IDENTITY {
  .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
  .position = {0.0f, 0.0f, 0.0f},
};

static_assert(OpenXRApiLayerName.size() <= XR_MAX_API_LAYER_NAME_SIZE);
static_assert(
  OpenXRApiLayerDescription.size() <= XR_MAX_API_LAYER_DESCRIPTION_SIZE);

// Don't use a unique_ptr as on process exit, windows doesn't clean these up
// in a useful order, and Microsoft recommend just leaking resources on
// thread/process exit
//
// In this case, it leads to an infinite hang on ^C
static OpenXRKneeboard* gKneeboard {nullptr};

static OpenXRRuntimeID gRuntime {};
static PFN_vkGetInstanceProcAddr gPFN_vkGetInstanceProcAddr {nullptr};
static const VkAllocationCallbacks* gVKAllocator {nullptr};

static HMODULE LibVulkan() {
  static wil::unique_hmodule data {LoadLibraryW(L"vulkan-1.dll")};
  return data.get();
}

// xrResultAsString exists, but isn't reliably giving useful results, e.g.
// it fails on the Meta XR Simulator.
static std::string xrresult_to_string(const XrResult code) {
  // xrResultAsString exists, but isn't reliably giving useful results, e.g.
  // it fails on the Meta XR Simulator.
  switch (code) {
#define XR_RESULT_CASE(enum_name, value) \
  case enum_name: \
    return std::format("{} ({})", #enum_name, static_cast<int>(code));
    XR_LIST_ENUM_XrResult(XR_RESULT_CASE);
#undef XR_RESULT_CASE
    default:
      return std::to_string(static_cast<int>(code));
  }
}

static inline XrResult check_xrresult(
  XrResult code,
  const std::source_location& loc = std::source_location::current()) {
  if (XR_SUCCEEDED(code)) [[likely]] {
    return code;
  }

  const auto codeAsString = xrresult_to_string(code);
  fatal(loc, "OpenXR call failed: {}", codeAsString);
}

OpenXRKneeboard::OpenXRKneeboard(
  XrInstance instance,
  XrSystemId system,
  XrSession session,
  OpenXRRuntimeID runtimeID,
  const std::shared_ptr<OpenXRNext>& next)
  : mOpenXR(next), mXRInstance(instance), mSession(session) {
  dprint("{}", __FUNCTION__);
  VDXROVR_TraceLoggingScope("OpenXRKneeboard::OpenXRKneeboard()");

  XrSystemProperties systemProperties {
    .type = XR_TYPE_SYSTEM_PROPERTIES,
  };
  check_xrresult(
    next->xrGetSystemProperties(instance, system, &systemProperties));
  mMaxLayerCount = systemProperties.graphicsProperties.maxLayerCount;

  dprint("XR system: {}", std::string_view {systemProperties.systemName});
  // 'Max' appears to be a recommendation for the eyebox:
  // - ignoring it for quads appears to be widely compatible, and is common
  //   practice with other tools
  // - the spec for `XrSwapchainCreateInfo` only says I have to respect the
  //   graphics API's limits, not this one
  // - some runtimes (e.g. SteamVR) have a *really* small size here that
  //   prevents spriting.
  dprint(
    "System supports up to {} layers, with a suggested resolution of {}x{}",
    mMaxLayerCount,
    systemProperties.graphicsProperties.maxSwapchainImageWidth,
    systemProperties.graphicsProperties.maxSwapchainImageHeight);

  mRenderCacheKeys.fill(~(0ui64));

  XrReferenceSpaceCreateInfo referenceSpace {
    .type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO,
    .next = nullptr,
    .referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL,
    .poseInReferenceSpace = XR_POSEF_IDENTITY,
  };

  auto oxr = next.get();

  check_xrresult(
    oxr->xrCreateReferenceSpace(session, &referenceSpace, &mLocalSpace));

  referenceSpace.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  check_xrresult(
    oxr->xrCreateReferenceSpace(session, &referenceSpace, &mViewSpace));

  mIsVarjoRuntime = std::string_view(runtimeID.mName).starts_with("Varjo");
  if (mIsVarjoRuntime) {
    dprint("Varjo runtime detected");
  }
  mGestureTracker = std::make_unique<OpenXRGestureTracker>(
    instance, system, session, next, gHaveXR_EXT_hand_tracking_data_source);
  mMirror = std::make_unique<OpenXRMirror>();

  this->EnsureOwnActionSpacesCreated();
}

void OpenXRKneeboard::EnsureOwnActionSpacesCreated() {
  if (!gManipActionSet || !mOpenXR || !mOpenXR->xrCreateActionSpace) {
    return;
  }
  const std::array<XrPath, 2> handPaths {gLeftHandPath, gRightHandPath};
  for (size_t i = 0; i < 2; ++i) {
    if (handPaths[i] == XR_NULL_PATH) {
      continue;
    }
    if (!mOwnAimSpaces[i] && gManipAimPoseAction) {
      XrActionSpaceCreateInfo aimInfo {
        .type = XR_TYPE_ACTION_SPACE_CREATE_INFO,
        .next = nullptr,
        .action = gManipAimPoseAction,
        .subactionPath = handPaths[i],
        .poseInActionSpace = XR_POSEF_IDENTITY,
      };
      if (XR_FAILED(mOpenXR->xrCreateActionSpace(
            mSession, &aimInfo, &mOwnAimSpaces[i]))) {
        mOwnAimSpaces[i] = XR_NULL_HANDLE;
      }
    }
    if (!mOwnGripSpaces[i] && gManipGripPoseAction) {
      XrActionSpaceCreateInfo gripInfo {
        .type = XR_TYPE_ACTION_SPACE_CREATE_INFO,
        .next = nullptr,
        .action = gManipGripPoseAction,
        .subactionPath = handPaths[i],
        .poseInActionSpace = XR_POSEF_IDENTITY,
      };
      if (XR_FAILED(mOpenXR->xrCreateActionSpace(
            mSession, &gripInfo, &mOwnGripSpaces[i]))) {
        mOwnGripSpaces[i] = XR_NULL_HANDLE;
      }
    }
  }
}

OpenXRKneeboard::~OpenXRKneeboard() {
  VDXROVR_TraceLoggingScope("OpenXRKneeboard::~OpenXRKneeboard()");
  for (auto& space : mOwnAimSpaces) {
    if (space) {
      mOpenXR->xrDestroySpace(space);
      space = XR_NULL_HANDLE;
    }
  }
  for (auto& space : mOwnGripSpaces) {
    if (space) {
      mOpenXR->xrDestroySpace(space);
      space = XR_NULL_HANDLE;
    }
  }
  if (mLocalSpace) {
    mOpenXR->xrDestroySpace(mLocalSpace);
  }
  if (mViewSpace) {
    mOpenXR->xrDestroySpace(mViewSpace);
  }
  this->FlushRetiredSwapchains(true);
  if (mSwapchain) {
    mOpenXR->xrDestroySwapchain(mSwapchain);
    mSwapchain = {};
  }
}

void OpenXRKneeboard::FlushRetiredSwapchains(const bool forceAll) noexcept {
  constexpr uint64_t kRetireGraceFrames = 4u;
  auto it = mRetiredSwapchains.begin();
  while (it != mRetiredSwapchains.end()) {
    if (forceAll || mEndFrameCount >= (it->mRetiredAtFrame + kRetireGraceFrames)) {
      const XrSwapchain oldSc = it->mSwapchain;
      it = mRetiredSwapchains.erase(it);
      if (oldSc) {
        try {
          if (!forceAll) {
            this->ReleaseSwapchainResources(oldSc);
          }
          if (mOpenXR) {
            mOpenXR->xrDestroySwapchain(oldSc);
          }
        } catch (...) {
          dprint.Warning("Exception while retiring old OpenXR overlay swapchain");
        }
      }
    } else {
      ++it;
    }
  }
}

OpenXRNext* OpenXRKneeboard::GetOpenXR() { return mOpenXR.get(); }

XrResult OpenXRKneeboard::xrEndFrame(
  XrSession session,
  const XrFrameEndInfo* frameEndInfo) {
  struct EndFrameEpochGuard {
    OpenXRKneeboard* mSelf;
    ~EndFrameEpochGuard() noexcept {
      if (mSelf) {
        mSelf->OnEndFrameComplete();
      }
    }
  } endFrameEpochGuard {this};
  VDXROVR_TraceLoggingScopedActivity(
    activity, "OpenXRKneeboard::xrEndFrame()");
  if (frameEndInfo->layerCount == 0) {
    TraceLoggingWriteTagged(activity, "No game layers.");
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }

  auto& shm = this->GetSHM();

  if (!shm) {
    TraceLoggingWriteTagged(activity, "No SHM");
    if (mHadSHMFrame) {
      mHadSHMFrame = false;
      this->ResetManipulationForSessionReconnect();
      mSpriteAtlas.reset();
      mSpriteAtlasCacheKey = 0;
    }
    if (mMirror && mMirror->HasActiveConsumer()) {
      const auto hmdPoseNoShm = this->GetHMDPose(frameEndInfo->displayTime);
      VRMirrorSettings defaultMirror {};
      defaultMirror.mEnabled = true;
      defaultMirror.mShowOverlays = false;
      this->CaptureAndPublishMirror(
        frameEndInfo,
        std::span<const XrCompositionLayerBaseHeader* const>(
          frameEndInfo->layers, frameEndInfo->layerCount),
        defaultMirror,
        hmdPoseNoShm,
        0.011f,
        XR_NULL_HANDLE,
        0u,
        false);
    }
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }

  ++mEndFrameCount;
  this->FlushRetiredSwapchains(false);

  try {
  auto frame = shm.MaybeGet();
  if (!frame) {
    if (mHadSHMFrame) {
      mHadSHMFrame = false;
      this->ResetManipulationForSessionReconnect();
      mSpriteAtlas.reset();
      mSpriteAtlasCacheKey = 0;
    }
    TraceLoggingWriteTagged(
      activity,
      "No frame",
      VDXROVR_TraceLoggingStringView(
        magic_enum::enum_name(frame.error()), "Error"));
    if (mMirror && mMirror->HasActiveConsumer()) {
      const auto hmdPoseNoShm = this->GetHMDPose(frameEndInfo->displayTime);
      VRMirrorSettings defaultMirror {};
      defaultMirror.mEnabled = true;
      defaultMirror.mShowOverlays = false;
      this->CaptureAndPublishMirror(
        frameEndInfo,
        std::span<const XrCompositionLayerBaseHeader* const>(
          frameEndInfo->layers, frameEndInfo->layerCount),
        defaultMirror,
        hmdPoseNoShm,
        0.011f,
        XR_NULL_HANDLE,
        0u,
        false);
    }
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }

  if (frame->mLayers.empty()) {
    if (mHadSHMFrame) {
      mHadSHMFrame = false;
      this->ResetManipulationForSessionReconnect();
      mSpriteAtlas.reset();
      mSpriteAtlasCacheKey = 0;
    }
    TraceLoggingWriteTagged(activity, "No SHM layers");
    const auto hmdPoseEmpty = this->GetHMDPose(frameEndInfo->displayTime);
    this->CaptureAndPublishMirror(
      frameEndInfo,
      std::span<const XrCompositionLayerBaseHeader* const>(
        frameEndInfo->layers, frameEndInfo->layerCount),
      frame->mConfig.mVR.mMirror,
      hmdPoseEmpty,
      0.011f,
      XR_NULL_HANDLE,
      0u,
      false);
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }
  mHadSHMFrame = true;
  const auto& destSprites = this->GetSpriteAtlas(*frame);
  const auto swapchainDimensions = destSprites.GetAtlasSize();

  if (mSwapchain && mSwapchainDimensions != swapchainDimensions) {
    VDXROVR_TraceLoggingScope("RetireSwapchain");
    // Keep the previous swapchain alive for 4 frames so the GPU & OpenXR
    // compositor finish presenting the prior frame before destruction.
    mRetiredSwapchains.push_back({mSwapchain, mEndFrameCount});
    mSwapchain = {};
  }

  if (!mSwapchain) {
    VDXROVR_TraceLoggingScope(
      "CreateSwapchain",
      TraceLoggingValue(swapchainDimensions.mWidth, "width"),
      TraceLoggingValue(swapchainDimensions.mHeight, "height"));
    mSwapchain = this->CreateSwapchain(session, swapchainDimensions);
    if (!mSwapchain) [[unlikely]] {
      dprint.Warning(
        "Failed to create {}x{} overlay swapchain; skipping overlay this frame",
        swapchainDimensions.mWidth,
        swapchainDimensions.mHeight);
      return mOpenXR->xrEndFrame(session, frameEndInfo);
    }
    mSwapchainDimensions = swapchainDimensions;
    dprint(
      "Created {}x{} swapchain",
      swapchainDimensions.mWidth,
      swapchainDimensions.mHeight);
  }
  this->EnsureManipActionSetAttached();

  bool manipAttached = false;
  bool alreadySyncedThisFrame = false;
  bool gameRecentlySynced = false;
  {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t sessKey = XrHandleKey(mSession);
    manipAttached = gManipAttachedSessions.contains(sessKey);
    auto& synced = gSyncedManipThisFrame[sessKey];
    alreadySyncedThisFrame = synced;
    synced = false;
    if (const auto syncIt = gLastGameSyncTime.find(sessKey);
        syncIt != gLastGameSyncTime.end()) {
      gameRecentlySynced = (std::chrono::steady_clock::now() - syncIt->second)
        < std::chrono::milliseconds(400);
    }
  }
  if (
    manipAttached && !alreadySyncedThisFrame && !gameRecentlySynced
    && mOpenXR->xrSyncActions) {
    XrActiveActionSet activeSet {
      .actionSet = gManipActionSet,
      .subactionPath = XR_NULL_PATH,
    };
    XrActionsSyncInfo syncInfo {
      .type = XR_TYPE_ACTIONS_SYNC_INFO,
      .next = nullptr,
      .countActiveActionSets = 1,
      .activeActionSets = &activeSet,
    };
    mOpenXR->xrSyncActions(mSession, &syncInfo);
  }

  const auto now = std::chrono::steady_clock::now();
  const float dt = mLastFrameTime
    ? std::chrono::duration<float>(now - *mLastFrameTime).count()
    : 0.016f;
  mLastFrameTime = now;
  const auto effectiveVR = this->GetEffectiveVRSettings(frame->mConfig.mVR);
  SHM::Config effectiveConfig = frame->mConfig;
  effectiveConfig.mVR = effectiveVR;

  const auto hmdPose = this->GetHMDPose(frameEndInfo->displayTime);
  std::array<std::optional<VRKneeboard::Pose>, 2> handMountPoses {};
  if (mGestureTracker) {
    mGestureTracker->LocateHands(mLocalSpace, frameEndInfo->displayTime);
    handMountPoses[0] =
      mGestureTracker->GetHandMountPose(VRFollowMode::LeftHand);
    handMountPoses[1] =
      mGestureTracker->GetHandMountPose(VRFollowMode::RightHand);
  }
  if (!handMountPoses[0]) {
    handMountPoses[0] = this->LocateAppHandMountPose(
      VRFollowMode::LeftHand, frameEndInfo->displayTime);
  }
  if (!handMountPoses[1]) {
    handMountPoses[1] = this->LocateAppHandMountPose(
      VRFollowMode::RightHand, frameEndInfo->displayTime);
  }

  const uint8_t preferredHand = effectiveVR.mHeadFollow.mPinnedHand == 1 ? 0 : 1;
  auto controllerInputs =
    this->BuildControllerInputs(preferredHand, frameEndInfo->displayTime);
  if (mGestureTracker) {
    const std::array<size_t, 2> handOrder {
      static_cast<size_t>(preferredHand % 2),
      static_cast<size_t>(1 - (preferredHand % 2)),
    };
    std::array<PassiveControllerSnapshot, 2> handFallbackPassive {};
    {
      std::scoped_lock lock(gHandSpaceMutex);
      const auto nowSnap = std::chrono::steady_clock::now();
      for (size_t hi = 0; hi < 2; ++hi) {
        if (
          (nowSnap - gControllerStates[hi].mLastActive)
          < std::chrono::milliseconds(1500)) {
          handFallbackPassive[hi] = {
            .mGripHeld = gControllerStates[hi].mGripHeld,
            .mTriggerHeld = gControllerStates[hi].mTriggerHeld,
            .mSecondaryHeld = gControllerStates[hi].mSecondaryHeld,
            .mMiddleHeld = gControllerStates[hi].mMiddleHeld,
            .mThumbstickY = gControllerStates[hi].mThumbstickY,
            .mThumbstickX = gControllerStates[hi].mThumbstickX,
          };
        }
      }
    }
    for (size_t slotIdx = 0; slotIdx < 2; ++slotIdx) {
      if (!controllerInputs[slotIdx].mValid) {
        const size_t handIdx = handOrder[slotIdx];
        if (
          const auto handRay =
            mGestureTracker->GetHandRayInputForHand(handIdx)) {
          controllerInputs[slotIdx] = *handRay;
          const auto& p = handFallbackPassive[handIdx];
          controllerInputs[slotIdx].mGripHeld =
            controllerInputs[slotIdx].mGripHeld || p.mGripHeld;
          controllerInputs[slotIdx].mTriggerHeld =
            controllerInputs[slotIdx].mTriggerHeld || p.mTriggerHeld;
          controllerInputs[slotIdx].mSecondaryHeld =
            controllerInputs[slotIdx].mSecondaryHeld || p.mSecondaryHeld;
          controllerInputs[slotIdx].mMiddleHeld =
            controllerInputs[slotIdx].mMiddleHeld || p.mMiddleHeld;
          if (std::abs(p.mThumbstickX) > std::abs(controllerInputs[slotIdx].mThumbstickX)) {
            controllerInputs[slotIdx].mThumbstickX = p.mThumbstickX;
          }
          if (std::abs(p.mThumbstickY) > std::abs(controllerInputs[slotIdx].mThumbstickY)) {
            controllerInputs[slotIdx].mThumbstickY = p.mThumbstickY;
          }
        }
      }
    }
  }

  this->UpdateControllerManipulation(
    effectiveConfig,
    frame->mLayers,
    hmdPose,
    handMountPoses,
    controllerInputs,
    dt);
  effectiveConfig.mVR = this->GetEffectiveVRSettings(frame->mConfig.mVR);
  auto vrLayers = this->GetLayers(
    effectiveConfig, frame->mLayers, hmdPose, dt, handMountPoses);
  if (mGestureTracker) {
    std::optional<VRKneeboard::Layer> activeLayer;
    for (const auto& l : vrLayers) {
      if (l.mLayerConfig->mLayerID == frame->mConfig.mGlobalInputLayerID) {
        activeLayer = l;
        break;
      }
    }
    mGestureTracker->PollLocatedGestures(
      hmdPose, activeLayer, frame->mConfig.mVR.mGestures);
  }
  const size_t availableLayerSlots = (frameEndInfo->layerCount < mMaxLayerCount)
    ? static_cast<size_t>(mMaxLayerCount - frameEndInfo->layerCount)
    : 0u;
  constexpr size_t kReservedGizmoSlots = 5u;
  constexpr size_t kMaxRenderableViews =
    (MaxViewCount > kReservedGizmoSlots)
      ? (MaxViewCount - kReservedGizmoSlots)
      : MaxViewCount;
  const auto layerCount = (std::min)(
    {vrLayers.size(), availableLayerSlots, kMaxRenderableViews});
  if (layerCount == 0) {
    TraceLoggingWriteTagged(activity, "No active layers");
    this->CaptureAndPublishMirror(
      frameEndInfo,
      std::span<const XrCompositionLayerBaseHeader* const>(
        frameEndInfo->layers, frameEndInfo->layerCount),
      effectiveConfig.mVR.mMirror,
      hmdPose,
      dt,
      XR_NULL_HANDLE,
      0u,
      false);
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }
  vrLayers.resize(layerCount);

  mNextCompositionLayers.clear();
  mNextCompositionLayers.reserve(frameEndInfo->layerCount + layerCount + 4);
  std::copy(
    frameEndInfo->layers,
    &frameEndInfo->layers[frameEndInfo->layerCount],
    std::back_inserter(mNextCompositionLayers));

  uint8_t topMost = static_cast<uint8_t>(layerCount - 1);
  inplace_vector<SHM::LayerSprite, MaxViewCount> layerSprites;
  inplace_vector<XrCompositionLayerQuad, MaxViewCount> addedXRLayers;
  const auto& visuals = this->GetManipulationVisuals();
  std::optional<PixelRect> targetDestRect;

  for (size_t layerIndex = 0; layerIndex < layerCount; ++layerIndex) {
    const auto [layer, params] = vrLayers.at(layerIndex);
    VDXROVR_TraceLoggingScopedActivity(
      layerActivity,
      "OpenXRKneeboard::xrEndFrame()/LayerSprites",
      TraceLoggingValue(layerIndex, "LayerIndex"),
      TraceLoggingHexUInt64(layer->mLayerID, "LayerID"),
      VDXROVR_TraceLoggingRect(
        layer->mVR.mLocationOnTexture, "LocationOnTexture"));
    uint8_t atlasIndex = static_cast<uint8_t>(layerIndex);
    for (size_t fi = 0; fi < frame->mLayers.size(); ++fi) {
      if (frame->mLayers[fi].mLayerID == layer->mLayerID) {
        atlasIndex = static_cast<uint8_t>(fi);
        break;
      }
    }
    if (atlasIndex >= kMaxRenderableViews) {
      continue;
    }
    const auto destRect = destSprites.GetRect(atlasIndex);
    const auto& sprite = layerSprites.push_back(
      SHM::LayerSprite {
        .mSourceRect = layer->mVR.mLocationOnTexture,
        .mDestRect = destRect,
        .mOpacity = params.mKneeboardOpacity,
      });
    TraceLoggingWriteTagged(
      layerActivity,
      "OpenXRKneeboard::xrEndFrame()/LayerSprites/Sprite",
      VDXROVR_TraceLoggingRect(sprite.mSourceRect, "SourceRect"),
      VDXROVR_TraceLoggingRect(sprite.mDestRect, "DestRect"),
      TraceLoggingValue(sprite.mOpacity, "Opacity"));
    if (layer->mLayerID == frame->mConfig.mGlobalInputLayerID) {
      topMost = static_cast<uint8_t>(layerIndex);
    }
    if (
      (visuals.mTargetLayerID != 0 && layer->mLayerID == visuals.mTargetLayerID)
      || (visuals.mTargetLayerID == 0
          && (!targetDestRect
              || layer->mLayerID == frame->mConfig.mGlobalInputLayerID))) {
      targetDestRect = destRect;
    }

    static_assert(
      SHM::SHARED_TEXTURE_IS_PREMULTIPLIED,
      "Use premultiplied alpha in shared texture, or pass "
      "XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT");
    const bool isPrimaryVisible = (layerIndex == 0);
    const auto layerEffectiveVR = this->GetEffectiveLayerVRSettings(
      frame->mConfig.mVR, layer->mLayerID, isPrimaryVisible);
    const auto updatedMode =
      GetEffectiveFollowMode(layerEffectiveVR.mHeadFollow);
    const bool useDirectViewSpace =
      !this->IsManipulationDragging()
      && updatedMode == VRFollowMode::HeadLocked
      && !layerEffectiveVR.mHeadFollow.mLockRoll
      && !layerEffectiveVR.mHeadFollow.mLockPitch;
    addedXRLayers.push_back({
      .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
      .next = nullptr,
      .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
      .space = useDirectViewSpace ? mViewSpace : mLocalSpace,
      .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
      .subImage =
        XrSwapchainSubImage {
          .swapchain = mSwapchain,
          .imageRect = destRect.StaticCast<int, XrRect2Di>(),
          .imageArrayIndex = 0,
        },
      .pose = useDirectViewSpace
        ? this->GetViewRelativeXrPosef(layerEffectiveVR.mHeadFollow)
        : this->GetXrPosef(params.mKneeboardPose),
      .size = {params.mKneeboardSize.x, params.mKneeboardSize.y},
    });
  }

  if (!addedXRLayers.empty() && topMost < addedXRLayers.size() && topMost != addedXRLayers.size() - 1) {
    std::swap(addedXRLayers.back(), addedXRLayers.at(topMost));
  }
  for (size_t i = 0; i < addedXRLayers.size(); ++i) {
    mNextCompositionLayers.push_back(
      reinterpret_cast<XrCompositionLayerBaseHeader*>(&addedXRLayers[i]));
  }

  const bool hasGizmoStrip =
    frame->mConfig.mTextureSize.mWidth >= 768
    && frame->mConfig.mTextureSize.mHeight > 680;

  if (hasGizmoStrip) {
    const uint32_t gizmoY = frame->mConfig.mTextureSize.mHeight - 680u;
    const PixelRect gizmoBeamSrc {{0u, gizmoY}, {32u, 32u}};
    const PixelRect gizmoReticleSrc {{32u, gizmoY}, {32u, 32u}};
    const PixelRect gizmoAmberSrc {{64u, gizmoY}, {32u, 32u}};
    const PixelRect gizmoGoldSrc {{96u, gizmoY}, {32u, 32u}};
    const PixelRect gizmoChevronSrc {{128u, gizmoY}, {128u, 32u}};
    const PixelRect gizmoDockSrc {{0u, gizmoY + 32u}, {768u, 72u}};
    const PixelRect gizmoKeyboardSrc {{0u, gizmoY + 104u}, {768u, 256u}};
    const PixelRect gizmoTabsMenuSrc {{0u, gizmoY + 360u}, {768u, 320u}};

    // Pass 1: Emit CRITICAL interactive visuals FIRST so the 16-sprite batch
    // budget can NEVER starve the laser beam, cursor reticle, chevron, dock,
    // tabs menu, or virtual keyboard. Optional highlights are deferred to Pass 2.
    std::vector<SHM::LayerSprite> optionalHighlights;
    optionalHighlights.reserve(12);

    // 1A. Laser beam (highest interactive priority so ray never disappears)
    if (
      visuals.mHasRay && mBeamAtlasIndex
      && layerSprites.size() < MaxViewCount
      && mNextCompositionLayers.size() < mMaxLayerCount
      && addedXRLayers.size() < MaxViewCount) {
      const Vector3 beamVec = visuals.mRayEndWorld - visuals.mRayStartWorld;
      const float beamLen = beamVec.Length();
      if (beamLen > 0.03f) {
        const PixelRect beamDest = destSprites.GetRect(*mBeamAtlasIndex);
        layerSprites.push_back({
          .mSourceRect = gizmoBeamSrc,
          .mDestRect = beamDest,
          .mOpacity = 0.80f,
        });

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
        const Pose beamPose {
          .mPosition = center,
          .mOrientation = Quaternion::CreateFromRotationMatrix(rotMat),
        };
        addedXRLayers.push_back({
          .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
          .next = nullptr,
          .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
          .space = mLocalSpace,
          .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
          .subImage =
            XrSwapchainSubImage {
              .swapchain = mSwapchain,
              .imageRect = beamDest.StaticCast<int, XrRect2Di>(),
              .imageArrayIndex = 0,
            },
          .pose = this->GetXrPosef(beamPose),
          .size = {0.006f, beamLen},
        });
        mNextCompositionLayers.push_back(
          reinterpret_cast<XrCompositionLayerBaseHeader*>(
            &addedXRLayers.back()));
      }
    }

    // 1B. On-board cursor reticle (drawn on top of the targeted overlay)
    if (
      (visuals.mEditModeActive || visuals.mContentPointerActive)
      && targetDestRect
      && (visuals.mTargetLayerID != 0 || visuals.mContentPointerActive)) {
      const PixelRect& dr = *targetDestRect;
      const uint32_t minDim =
        (std::min)(dr.mSize.mWidth, dr.mSize.mHeight);
      const uint32_t borderT =
        std::clamp(minDim / 110u, 3u, 8u);

      if (visuals.mHasHitOnBoard && layerSprites.size() < MaxViewCount) {
        const uint32_t rad = std::clamp(minDim / 36u, 10u, 22u);
        const uint32_t diam = rad * 2u;
        const uint32_t rawX = dr.Left()
          + static_cast<uint32_t>(
            std::clamp(visuals.mHitLocalU, 0.0f, 1.0f) * dr.mSize.mWidth);
        const uint32_t rawY = dr.Top()
          + static_cast<uint32_t>(
            std::clamp(visuals.mHitLocalV, 0.0f, 1.0f) * dr.mSize.mHeight);
        const uint32_t rx = std::clamp(
          rawX > rad ? (rawX - rad) : dr.Left(),
          dr.Left(),
          dr.Right() > diam ? (dr.Right() - diam) : dr.Left());
        const uint32_t ry = std::clamp(
          rawY > rad ? (rawY - rad) : dr.Top(),
          dr.Top(),
          dr.Bottom() > diam ? (dr.Bottom() - diam) : dr.Top());
        layerSprites.push_back({
          .mSourceRect = gizmoReticleSrc,
          .mDestRect = {{rx, ry}, {diam, diam}},
          .mOpacity = 1.0f,
        });
      }

      if (visuals.mEditModeActive && visuals.mTargetLayerID != 0) {
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {dr.mOffset, {dr.mSize.mWidth, borderT}},
          .mOpacity = 1.0f,
        });
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {{dr.Left(), dr.Bottom() - borderT}, {dr.mSize.mWidth, borderT}},
          .mOpacity = 1.0f,
        });
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {dr.mOffset, {borderT, dr.mSize.mHeight}},
          .mOpacity = 1.0f,
        });
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {{dr.Right() - borderT, dr.Top()}, {borderT, dr.mSize.mHeight}},
          .mOpacity = 1.0f,
        });
      }

      if (
        visuals.mEditModeActive
        && visuals.mHoveredCorner != EditCorner::None) {
        const uint32_t cSize = std::clamp(minDim / 20u, 18u, 38u);
        uint32_t cx = dr.Left();
        uint32_t cy = dr.Top();
        if (
          visuals.mHoveredCorner == EditCorner::NE
          || visuals.mHoveredCorner == EditCorner::SE) {
          cx = dr.Right() > cSize ? (dr.Right() - cSize) : dr.Left();
        }
        if (
          visuals.mHoveredCorner == EditCorner::SW
          || visuals.mHoveredCorner == EditCorner::SE) {
          cy = dr.Bottom() > cSize ? (dr.Bottom() - cSize) : dr.Top();
        }
        optionalHighlights.push_back({
          .mSourceRect = gizmoGoldSrc,
          .mDestRect = {{cx, cy}, {cSize, cSize}},
          .mOpacity = 1.0f,
        });
      }
    }

    // 1C. Collapsed chevrons & expanded dock bars (NEVER submit a quad whose
    // base sprite was not emitted into the swapchain atlas!)
    bool emittedChevronSprite = false;
    bool emittedDockSprite = false;
    for (const auto& dockBar : visuals.mDockBars) {
      if (
        mNextCompositionLayers.size() >= mMaxLayerCount
        || addedXRLayers.size() >= MaxViewCount) {
        break;
      }
      const bool isHoveredDock =
        (visuals.mHoveredDockLayerID == dockBar.mLayerID);
      if (!dockBar.mExpanded) {
        if (!mChevronAtlasIndex) {
          continue;
        }
        const PixelRect chevDest = destSprites.GetRect(*mChevronAtlasIndex);
        if (!emittedChevronSprite) {
          if (layerSprites.size() >= MaxViewCount) {
            continue;
          }
          emittedChevronSprite = true;
          layerSprites.push_back({
            .mSourceRect = gizmoChevronSrc,
            .mDestRect = chevDest,
            .mOpacity = isHoveredDock ? 1.0f : 0.94f,
          });
          if (isHoveredDock) {
            optionalHighlights.push_back({
              .mSourceRect = gizmoGoldSrc,
              .mDestRect = chevDest,
              .mOpacity = 0.24f,
            });
          }
        }
        addedXRLayers.push_back({
          .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
          .next = nullptr,
          .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
          .space = mLocalSpace,
          .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
          .subImage =
            XrSwapchainSubImage {
              .swapchain = mSwapchain,
              .imageRect = chevDest.StaticCast<int, XrRect2Di>(),
              .imageArrayIndex = 0,
            },
          .pose = this->GetXrPosef(dockBar.mPose),
          .size = {dockBar.mSize.x, dockBar.mSize.y},
        });
        mNextCompositionLayers.push_back(
          reinterpret_cast<XrCompositionLayerBaseHeader*>(
            &addedXRLayers.back()));
        continue;
      }

      if (!mDockAtlasIndex) {
        continue;
      }
      const PixelRect dockDest = destSprites.GetRect(*mDockAtlasIndex);
      if (!emittedDockSprite) {
        if (layerSprites.size() >= MaxViewCount) {
          continue;
        }
        emittedDockSprite = true;
        layerSprites.push_back({
          .mSourceRect = gizmoDockSrc,
          .mDestRect = dockDest,
          .mOpacity = 0.96f,
        });
      }
      if (visuals.mDockBars.size() > 1) {
        const auto barMode = GetEffectiveFollowMode(dockBar.mEffectiveHeadFollow);
        float au0 = 0.0f;
        float au1 = 0.0f;
        if (barMode == VRFollowMode::WorldLocked) {
          au0 = 0.008f; au1 = 0.104f;
        } else if (
          barMode == VRFollowMode::HeadFollowLazy
          || barMode == VRFollowMode::HeadFollowSmooth
          || barMode == VRFollowMode::HeadLocked) {
          au0 = 0.110f; au1 = 0.236f;
        } else if (barMode == VRFollowMode::LeftHand) {
          au0 = 0.242f; au1 = 0.344f;
        } else if (barMode == VRFollowMode::RightHand) {
          au0 = 0.350f; au1 = 0.452f;
        }
        if (au1 > au0) {
          const uint32_t ax = dockDest.Left()
            + static_cast<uint32_t>(au0 * dockDest.mSize.mWidth);
          const uint32_t aw =
            static_cast<uint32_t>((au1 - au0) * dockDest.mSize.mWidth);
          optionalHighlights.push_back({
            .mSourceRect = gizmoAmberSrc,
            .mDestRect = {{ax, dockDest.Top() + 10u}, {aw, dockDest.mSize.mHeight - 20u}},
            .mOpacity = 0.32f,
          });
        }
      }
      if (
        visuals.mHasTabsMenu
        && visuals.mTabsMenuLayerID == dockBar.mLayerID) {
        const uint32_t tx = dockDest.Left()
          + static_cast<uint32_t>(0.630f * dockDest.mSize.mWidth);
        const uint32_t tw =
          static_cast<uint32_t>((0.722f - 0.630f) * dockDest.mSize.mWidth);
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {{tx, dockDest.Top() + 10u}, {tw, dockDest.mSize.mHeight - 20u}},
          .mOpacity = 0.36f,
        });
      }
      if (
        visuals.mHasKeyboard
        && visuals.mKeyboardLayerID == dockBar.mLayerID) {
        const uint32_t kx = dockDest.Left()
          + static_cast<uint32_t>(0.728f * dockDest.mSize.mWidth);
        const uint32_t kw =
          static_cast<uint32_t>((0.794f - 0.728f) * dockDest.mSize.mWidth);
        optionalHighlights.push_back({
          .mSourceRect = gizmoAmberSrc,
          .mDestRect = {{kx, dockDest.Top() + 10u}, {kw, dockDest.mSize.mHeight - 20u}},
          .mOpacity = 0.36f,
        });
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
          const uint32_t hx = dockDest.Left()
            + static_cast<uint32_t>(u0 * dockDest.mSize.mWidth);
          const uint32_t hw =
            static_cast<uint32_t>((u1 - u0) * dockDest.mSize.mWidth);
          optionalHighlights.push_back({
            .mSourceRect = gizmoGoldSrc,
            .mDestRect = {{hx, dockDest.Top() + 8u}, {hw, dockDest.mSize.mHeight - 16u}},
            .mOpacity = 0.24f,
          });
        }
      }
      addedXRLayers.push_back({
        .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
        .next = nullptr,
        .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
        .space = mLocalSpace,
        .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
        .subImage =
          XrSwapchainSubImage {
            .swapchain = mSwapchain,
            .imageRect = dockDest.StaticCast<int, XrRect2Di>(),
            .imageArrayIndex = 0,
          },
        .pose = this->GetXrPosef(dockBar.mPose),
        .size = {dockBar.mSize.x, dockBar.mSize.y},
      });
      mNextCompositionLayers.push_back(
        reinterpret_cast<XrCompositionLayerBaseHeader*>(
          &addedXRLayers.back()));
    }

    // 1D. Tabs Manager panel
    if (
      visuals.mHasTabsMenu && mTabsMenuAtlasIndex
      && layerSprites.size() < MaxViewCount
      && mNextCompositionLayers.size() < mMaxLayerCount
      && addedXRLayers.size() < MaxViewCount) {
      const PixelRect tmDest = destSprites.GetRect(*mTabsMenuAtlasIndex);
      layerSprites.push_back({
        .mSourceRect = gizmoTabsMenuSrc,
        .mDestRect = tmDest,
        .mOpacity = 0.97f,
      });
      if (
        visuals.mTabsMenuHovered
        && visuals.mTabsMenuHoveredU1 > visuals.mTabsMenuHoveredU0
        && visuals.mTabsMenuHoveredV1 > visuals.mTabsMenuHoveredV0) {
        const uint32_t hx = tmDest.Left()
          + static_cast<uint32_t>(visuals.mTabsMenuHoveredU0 * tmDest.mSize.mWidth);
        const uint32_t hy = tmDest.Top()
          + static_cast<uint32_t>(visuals.mTabsMenuHoveredV0 * tmDest.mSize.mHeight);
        const uint32_t hw = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mTabsMenuHoveredU1 - visuals.mTabsMenuHoveredU0) * tmDest.mSize.mWidth));
        const uint32_t hh = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mTabsMenuHoveredV1 - visuals.mTabsMenuHoveredV0) * tmDest.mSize.mHeight));
        optionalHighlights.push_back({
          .mSourceRect = gizmoGoldSrc,
          .mDestRect = {{hx, hy}, {hw, hh}},
          .mOpacity = 0.24f,
        });
      }
      addedXRLayers.push_back({
        .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
        .next = nullptr,
        .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
        .space = mLocalSpace,
        .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
        .subImage =
          XrSwapchainSubImage {
            .swapchain = mSwapchain,
            .imageRect = tmDest.StaticCast<int, XrRect2Di>(),
            .imageArrayIndex = 0,
          },
        .pose = this->GetXrPosef(visuals.mTabsMenuPose),
        .size = {visuals.mTabsMenuSize.x, visuals.mTabsMenuSize.y},
      });
      mNextCompositionLayers.push_back(
        reinterpret_cast<XrCompositionLayerBaseHeader*>(
          &addedXRLayers.back()));
    }

    // 1E. Virtual Keyboard panel
    if (
      visuals.mHasKeyboard && mKeyboardAtlasIndex
      && layerSprites.size() < MaxViewCount
      && mNextCompositionLayers.size() < mMaxLayerCount
      && addedXRLayers.size() < MaxViewCount) {
      const PixelRect kbDest = destSprites.GetRect(*mKeyboardAtlasIndex);
      layerSprites.push_back({
        .mSourceRect = gizmoKeyboardSrc,
        .mDestRect = kbDest,
        .mOpacity = 0.96f,
      });
      if (
        visuals.mKeyboardHovered
        && visuals.mKeyboardHoveredU1 > visuals.mKeyboardHoveredU0
        && visuals.mKeyboardHoveredV1 > visuals.mKeyboardHoveredV0) {
        const uint32_t hx = kbDest.Left()
          + static_cast<uint32_t>(visuals.mKeyboardHoveredU0 * kbDest.mSize.mWidth);
        const uint32_t hy = kbDest.Top()
          + static_cast<uint32_t>(visuals.mKeyboardHoveredV0 * kbDest.mSize.mHeight);
        const uint32_t hw = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mKeyboardHoveredU1 - visuals.mKeyboardHoveredU0) * kbDest.mSize.mWidth));
        const uint32_t hh = (std::max)(
          4u,
          static_cast<uint32_t>(
            (visuals.mKeyboardHoveredV1 - visuals.mKeyboardHoveredV0) * kbDest.mSize.mHeight));
        optionalHighlights.push_back({
          .mSourceRect = gizmoGoldSrc,
          .mDestRect = {{hx, hy}, {hw, hh}},
          .mOpacity = 0.28f,
        });
      }
      addedXRLayers.push_back({
        .type = XR_TYPE_COMPOSITION_LAYER_QUAD,
        .next = nullptr,
        .layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
        .space = mLocalSpace,
        .eyeVisibility = XR_EYE_VISIBILITY_BOTH,
        .subImage =
          XrSwapchainSubImage {
            .swapchain = mSwapchain,
            .imageRect = kbDest.StaticCast<int, XrRect2Di>(),
            .imageArrayIndex = 0,
          },
        .pose = this->GetXrPosef(visuals.mKeyboardPose),
        .size = {visuals.mKeyboardSize.x, visuals.mKeyboardSize.y},
      });
      mNextCompositionLayers.push_back(
        reinterpret_cast<XrCompositionLayerBaseHeader*>(
          &addedXRLayers.back()));
    }

    // Pass 2: Emit optional translucent hover/active/border highlights with any
    // remaining sprite slots so they never crowd out essential UI or the beam.
    for (const auto& hi : optionalHighlights) {
      if (layerSprites.size() >= MaxViewCount) {
        break;
      }
      layerSprites.push_back(hi);
    }
  }
  uint32_t swapchainTextureIndex {~(0ui32)};
  bool acquiredImage = false;
  {
    VDXROVR_TraceLoggingScope("AcquireSwapchainImage");
    const auto acqRes = mOpenXR->xrAcquireSwapchainImage(
      mSwapchain, nullptr, &swapchainTextureIndex);
    if (XR_FAILED(acqRes)) [[unlikely]] {
      dprint.Warning("xrAcquireSwapchainImage failed: {}", xrresult_to_string(acqRes));
      return mOpenXR->xrEndFrame(session, frameEndInfo);
    }
    acquiredImage = true;
  }

  {
    VDXROVR_TraceLoggingScope("WaitSwapchainImage");
    XrSwapchainImageWaitInfo waitInfo {
      .type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO,
      .timeout = 100000000LL, // 100ms bounded wait so overlay never hangs the VR game
    };
    const auto waitRes = mOpenXR->xrWaitSwapchainImage(mSwapchain, &waitInfo);
    if (XR_FAILED(waitRes)) [[unlikely]] {
      dprint.Warning("xrWaitSwapchainImage failed: {}", xrresult_to_string(waitRes));
      mOpenXR->xrReleaseSwapchainImage(mSwapchain, nullptr);
      return mOpenXR->xrEndFrame(session, frameEndInfo);
    }
  }

  try {
    VDXROVR_TraceLoggingScope("RenderLayers()");
    this->RenderLayers(
      mSwapchain, swapchainTextureIndex, *std::move(frame), layerSprites);
  } catch (const std::exception& e) {
    dprint.Warning("RenderLayers threw during SHM/resize transition: {}", e.what());
    if (acquiredImage) {
      mOpenXR->xrReleaseSwapchainImage(mSwapchain, nullptr);
    }
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  } catch (...) {
    dprint.Warning("RenderLayers threw unknown exception during SHM/resize transition");
    if (acquiredImage) {
      mOpenXR->xrReleaseSwapchainImage(mSwapchain, nullptr);
    }
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }

  {
    VDXROVR_TraceLoggingScope("xrReleaseSwapchainImage()");
    const auto relRes = mOpenXR->xrReleaseSwapchainImage(mSwapchain, nullptr);
    if (XR_FAILED(relRes)) [[unlikely]] {
      dprint.Warning("xrReleaseSwapchainImage failed: {}", xrresult_to_string(relRes));
      return mOpenXR->xrEndFrame(session, frameEndInfo);
    }
  }

  this->CaptureAndPublishMirror(
    frameEndInfo,
    mNextCompositionLayers,
    effectiveVR.mMirror,
    hmdPose,
    dt,
    mSwapchain,
    swapchainTextureIndex,
    true);

  XrFrameEndInfo nextFrameEndInfo {*frameEndInfo};
  nextFrameEndInfo.layers = mNextCompositionLayers.data();
  nextFrameEndInfo.layerCount =
    static_cast<uint32_t>(mNextCompositionLayers.size());

  XrResult nextResult {};
  {
    VDXROVR_TraceLoggingScope("next_xrEndFrame");
    nextResult = mOpenXR->xrEndFrame(session, &nextFrameEndInfo);
  }
  if (!XR_SUCCEEDED(nextResult)) [[unlikely]] {
    const auto codeAsString = xrresult_to_string(nextResult);
    dprint.Warning("Next xrEndFrame failed: {}", codeAsString);
  }
  return nextResult;
  } catch (const std::exception& e) {
    dprint.Warning("OpenXRKneeboard::xrEndFrame recovered from exception: {}", e.what());
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  } catch (...) {
    dprint.Warning("OpenXRKneeboard::xrEndFrame recovered from unknown exception");
    return mOpenXR->xrEndFrame(session, frameEndInfo);
  }
}

void OpenXRKneeboard::CaptureAndPublishMirror(
  const XrFrameEndInfo* originalFrameEndInfo,
  const std::span<const XrCompositionLayerBaseHeader* const> composedLayers,
  const VRMirrorSettings& appSettings,
  const Pose& hmdPose,
  const float dtSeconds,
  const XrSwapchain overlaySwapchain,
  const uint32_t overlayImageIndex,
  const bool hasOverlay) noexcept {
  if (!mMirror || !originalFrameEndInfo) {
    return;
  }
  const bool consumerActive = mMirror->HasActiveConsumer();
  if (!consumerActive && mMirrorConsumerWasActive) {
    mMirrorConsumerWasActive = false;
    try {
      this->OnMirrorConsumerInactive();
    } catch (...) {
    }
  }
  if (!appSettings.mEnabled && !consumerActive) {
    return;
  }
  const auto effective = mMirror->ResolveEffectiveSettings(appSettings);
  uint32_t capW = 0u;
  uint32_t capH = 0u;
  uint32_t srcW = 0u;
  uint32_t srcH = 0u;
  std::span<const uint8_t> pixels {};
  if (consumerActive) {
    mMirrorConsumerWasActive = true;
    OpenXRMirror::CaptureRequest req {};
    if (mMirror->BuildCaptureRequest(
          originalFrameEndInfo,
          effective,
          overlaySwapchain,
          overlayImageIndex,
          hasOverlay,
          req)) {
      if (!req.mHasProjection) {
        req.mProjSpace = mLocalSpace;
        const XrPosef hmdXrPose = this->GetXrPosef(hmdPose);
        req.mLeftPose = hmdXrPose;
        req.mRightPose = hmdXrPose;
        req.mLeftOrientation = hmdXrPose.orientation;
        req.mRightOrientation = hmdXrPose.orientation;
      }

      if (
        !composedLayers.empty() && static_cast<bool>(req.mProjSpace)
        && mOpenXR && mOpenXR->xrLocateSpace) {
        constexpr XrSpaceLocationFlags kValidPoseFlags =
          XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
          | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        const XrPosef hmdXrPose = this->GetXrPosef(hmdPose);

        XrPosef localToProj = XR_POSEF_IDENTITY;
        XrPosef viewToProj = hmdXrPose;
        bool hasLocalToProj = false;
        bool hasViewToProj = false;

        if (static_cast<bool>(mLocalSpace)) {
          if (VRMirrorHandleToUInt64(mLocalSpace) == VRMirrorHandleToUInt64(req.mProjSpace)) {
            localToProj = XR_POSEF_IDENTITY;
            hasLocalToProj = true;
          } else {
            XrSpaceLocation loc {.type = XR_TYPE_SPACE_LOCATION};
            if (
              XR_SUCCEEDED(mOpenXR->xrLocateSpace(
                mLocalSpace,
                req.mProjSpace,
                originalFrameEndInfo->displayTime,
                &loc))
              && (loc.locationFlags & kValidPoseFlags) == kValidPoseFlags) {
              localToProj = loc.pose;
              hasLocalToProj = true;
            }
          }
        }
        if (static_cast<bool>(mViewSpace)) {
          if (VRMirrorHandleToUInt64(mViewSpace) == VRMirrorHandleToUInt64(req.mProjSpace)) {
            viewToProj = XR_POSEF_IDENTITY;
            hasViewToProj = true;
          } else {
            XrSpaceLocation loc {.type = XR_TYPE_SPACE_LOCATION};
            if (
              XR_SUCCEEDED(mOpenXR->xrLocateSpace(
                mViewSpace,
                req.mProjSpace,
                originalFrameEndInfo->displayTime,
                &loc))
              && (loc.locationFlags & kValidPoseFlags) == kValidPoseFlags) {
              viewToProj = loc.pose;
              hasViewToProj = true;
            }
          }
        }
        if (!hasLocalToProj && hasViewToProj) {
          localToProj =
            OpenXRMirror::ComposePose(viewToProj, OpenXRMirror::InversePose(hmdXrPose));
          hasLocalToProj = true;
        }
        if (!hasViewToProj && hasLocalToProj) {
          viewToProj = OpenXRMirror::ComposePose(localToProj, hmdXrPose);
          hasViewToProj = true;
        }

        const bool hasOwnOvlHandle =
          hasOverlay && static_cast<bool>(overlaySwapchain);
        const uint64_t ovlScKey =
          hasOwnOvlHandle ? VRMirrorHandleToUInt64(overlaySwapchain) : 0ull;
        const uint64_t viewSpKey = VRMirrorHandleToUInt64(mViewSpace);
        const uint64_t localSpKey = VRMirrorHandleToUInt64(mLocalSpace);
        const uint64_t projSpKey = VRMirrorHandleToUInt64(req.mProjSpace);

        struct SpaceCacheEntry {
          uint64_t mKey {0};
          XrPosef mPose {XR_POSEF_IDENTITY};
          bool mValid {false};
        };
        std::array<SpaceCacheEntry, 8> spaceCache {};
        size_t spaceCacheCount = 0u;

        const auto resolveSpacePose = [&](const XrSpace space, XrPosef& outPose) -> bool {
          if (!static_cast<bool>(space)) {
            return false;
          }
          const uint64_t spKey = VRMirrorHandleToUInt64(space);
          if (spKey == projSpKey) {
            outPose = XR_POSEF_IDENTITY;
            return true;
          }
          if (static_cast<bool>(mViewSpace) && spKey == viewSpKey) {
            if (!hasViewToProj) {
              return false;
            }
            outPose = viewToProj;
            return true;
          }
          if (static_cast<bool>(mLocalSpace) && spKey == localSpKey) {
            if (!hasLocalToProj) {
              return false;
            }
            outPose = localToProj;
            return true;
          }
          for (size_t ci = 0u; ci < spaceCacheCount; ++ci) {
            if (spaceCache[ci].mKey == spKey) {
              if (!spaceCache[ci].mValid) {
                return false;
              }
              outPose = spaceCache[ci].mPose;
              return true;
            }
          }
          XrSpaceLocation qLoc {.type = XR_TYPE_SPACE_LOCATION};
          const bool ok =
            XR_SUCCEEDED(mOpenXR->xrLocateSpace(
              space,
              req.mProjSpace,
              originalFrameEndInfo->displayTime,
              &qLoc))
            && (qLoc.locationFlags & kValidPoseFlags) == kValidPoseFlags;
          if (spaceCacheCount < spaceCache.size()) {
            spaceCache[spaceCacheCount++] = {
              .mKey = spKey,
              .mPose = ok ? qLoc.pose : XR_POSEF_IDENTITY,
              .mValid = ok,
            };
          }
          if (!ok) {
            return false;
          }
          outPose = qLoc.pose;
          return true;
        };

        const size_t startLayerIdx = req.mHasProjection
          ? static_cast<size_t>(req.mPrimaryProjectionIndex) + 1u
          : 0u;
        for (size_t li = startLayerIdx; li < composedLayers.size(); ++li) {
          if (req.mOverlayQuadCount >= OpenXRMirror::kMaxOverlayQuads) {
            break;
          }
          const auto* layerHdr = composedLayers[li];
          if (!layerHdr) {
            continue;
          }
          if (layerHdr->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* quad =
              reinterpret_cast<const XrCompositionLayerQuad*>(layerHdr);
            if (!static_cast<bool>(quad->subImage.swapchain)) {
              continue;
            }
            const bool isOwnOverlay = hasOwnOvlHandle
              && (VRMirrorHandleToUInt64(quad->subImage.swapchain) == ovlScKey);
            if (isOwnOverlay && !effective.mShowOverlays) {
              continue;
            }
            if (quad->size.width <= 1e-4f || quad->size.height <= 1e-4f) {
              continue;
            }
            XrPosef spaceInProj = XR_POSEF_IDENTITY;
            if (!resolveSpacePose(quad->space, spaceInProj)) {
              continue;
            }
            const XrPosef quadInProj =
              OpenXRMirror::ComposePose(spaceInProj, quad->pose);
            uint8_t eyeVis = 0u;
            if (quad->eyeVisibility == XR_EYE_VISIBILITY_LEFT) {
              eyeVis = 1u;
            } else if (quad->eyeVisibility == XR_EYE_VISIBILITY_RIGHT) {
              eyeVis = 2u;
            }
            req.mOverlayQuads[req.mOverlayQuadCount++] = OpenXRMirror::OverlayQuad {
              .mPoseInProjSpace = quadInProj,
              .mWidth = quad->size.width,
              .mHeight = quad->size.height,
              .mSubRect = quad->subImage.imageRect,
              .mSubU0 = 0.0f,
              .mSubU1 = 1.0f,
              .mEyeVisibility = eyeVis,
              .mSwapchain = quad->subImage.swapchain,
              .mArrayIndex = quad->subImage.imageArrayIndex,
              .mBlendMode = OpenXRMirror::ResolveLayerBlendMode(quad->layerFlags),
              .mTextureIndex = 0u,
              .mIsOwnOverlay = isOwnOverlay,
            };
          } else if (layerHdr->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            const auto* cyl =
              reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layerHdr);
            if (!static_cast<bool>(cyl->subImage.swapchain)) {
              continue;
            }
            const bool isOwnOverlay = hasOwnOvlHandle
              && (VRMirrorHandleToUInt64(cyl->subImage.swapchain) == ovlScKey);
            if (isOwnOverlay && !effective.mShowOverlays) {
              continue;
            }
            XrPosef spaceInProj = XR_POSEF_IDENTITY;
            if (!resolveSpacePose(cyl->space, spaceInProj)) {
              continue;
            }
            const XrPosef cylInProj =
              OpenXRMirror::ComposePose(spaceInProj, cyl->pose);
            const uint32_t remaining =
              static_cast<uint32_t>(OpenXRMirror::kMaxOverlayQuads)
              - req.mOverlayQuadCount;
            const uint32_t added = OpenXRMirror::TessellateCylinderToQuads(
              *cyl,
              cylInProj,
              isOwnOverlay,
              12u,
              &req.mOverlayQuads[req.mOverlayQuadCount],
              remaining);
            req.mOverlayQuadCount += added;
          }
        }
      }
      try {
        if (this->CaptureMirrorFrame(
              req, mMirrorCaptureScratch, capW, capH, srcW, srcH)
            && !mMirrorCaptureScratch.empty()) {
          pixels = mMirrorCaptureScratch;
        }
      } catch (...) {
      }
    }
  }
  mMirror->PublishEndFrame(
    originalFrameEndInfo,
    composedLayers,
    effective,
    hmdPose,
    dtSeconds,
    this->GetMirrorGraphicsApi(),
    pixels,
    capW,
    capH,
    srcW,
    srcH);
}

OpenXRKneeboard::Pose OpenXRKneeboard::GetHMDPose(XrTime displayTime) {
  VDXROVR_TraceLoggingScopedActivity(
    activity,
    "OpenXRKNeeboard::GetHMDPose()",
    TraceLoggingValue(displayTime, "displayTime"));
  static Pose sCache {};
  static XrTime sCacheKey {};
  if (displayTime == sCacheKey) {
    activity.StopWithResult("Using Cached Value");
    return sCache;
  }

  XrSpaceLocation location {.type = XR_TYPE_SPACE_LOCATION};
  const auto locateResult =
    mOpenXR->xrLocateSpace(mViewSpace, mLocalSpace, displayTime, &location);
  if (locateResult != XR_SUCCESS) {
    TraceLoggingWriteStop(
      activity,
      "OpenXRKneeboard::GetHMDPose()",
      TraceLoggingValue("locateFailed", "result"),
      TraceLoggingValue(static_cast<int64_t>(locateResult), "xrResult"),
      TraceLoggingValue(
        std::string(xrresult_to_string(locateResult)).c_str(),
        "xrResultString"));
    activity.CancelAutoStop();
    return {};
  }

  const auto desiredFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
    | XR_SPACE_LOCATION_POSITION_VALID_BIT;
  if ((location.locationFlags & desiredFlags) != desiredFlags) {
    activity.StopWithResult("missingFlags");
    return {};
  }

  const auto& p = location.pose.position;
  const auto& o = location.pose.orientation;
  sCache = {
    .mPosition = {p.x, p.y, p.z},
    .mOrientation = {o.x, o.y, o.z, o.w},
  };
  sCacheKey = displayTime;
  return sCache;
}

namespace {
std::vector<XrSpace> CollectRankedAppSpacesLocked(
  XrSession session,
  const size_t handIdx,
  const bool preferGrip,
  const std::chrono::steady_clock::time_point now) {
  struct RankedEntry {
    XrSpace mSpace {XR_NULL_HANDLE};
    bool mRecent {false};
    int mPrimaryScore {0};
    int mSecondaryScore {0};
    uint64_t mOrder {0};
  };
  const XrPath handPath = (handIdx == 0) ? gLeftHandPath : gRightHandPath;
  std::vector<RankedEntry> ranked;
  ranked.reserve(gTrackedActionSpaces.size());
  for (const auto& entry : gTrackedActionSpaces) {
    if (!entry.mSpace || !SameXrHandle(entry.mSession, session)) {
      continue;
    }
    const auto poseIt = gPoseActions.find(entry.mActionKey);
    const PoseActionInfo* poseInfo =
      (poseIt != gPoseActions.end()) ? &poseIt->second : nullptr;

    bool matchesHand = false;
    if (handPath != XR_NULL_PATH && entry.mSubactionPath == handPath) {
      matchesHand = true;
    } else if (entry.mSubactionPath == XR_NULL_PATH && poseInfo) {
      matchesHand = (handIdx == 0) ? poseInfo->mHasLeft : poseInfo->mHasRight;
    }
    if (!matchesHand) {
      continue;
    }
    const int gripScore = poseInfo ? poseInfo->mScore : 0;
    const int aimScore = poseInfo ? poseInfo->mAimScore : 0;
    const bool recent =
      entry.mLastLocatedActive.time_since_epoch().count() != 0
      && (now - entry.mLastLocatedActive) < std::chrono::milliseconds(2000);
    ranked.push_back({
      .mSpace = entry.mSpace,
      .mRecent = recent,
      .mPrimaryScore = preferGrip ? gripScore : aimScore,
      .mSecondaryScore = preferGrip ? aimScore : gripScore,
      .mOrder = entry.mCreationOrder,
    });
  }
  std::sort(
    ranked.begin(),
    ranked.end(),
    [](const RankedEntry& a, const RankedEntry& b) {
      if (a.mRecent != b.mRecent) {
        return a.mRecent;
      }
      if (a.mPrimaryScore != b.mPrimaryScore) {
        return a.mPrimaryScore > b.mPrimaryScore;
      }
      if (a.mSecondaryScore != b.mSecondaryScore) {
        return a.mSecondaryScore > b.mSecondaryScore;
      }
      return a.mOrder > b.mOrder;
    });
  std::vector<XrSpace> out;
  out.reserve(ranked.size());
  for (const auto& r : ranked) {
    const bool dup = std::any_of(out.begin(), out.end(), [&](XrSpace existing) {
      return SameXrHandle(existing, r.mSpace);
    });
    if (!dup) {
      out.push_back(r.mSpace);
    }
  }
  return out;
}
}// namespace

void OpenXRKneeboard::EnsureManipActionSetAttached() {
  if (!mOpenXR->xrAttachSessionActionSets) {
    return;
  }
  {
    std::scoped_lock lock(gHandSpaceMutex);
    if (
      gAttachedSessions.contains(XrHandleKey(mSession))
      || gGameCreatedAnyActionSet) {
      return;
    }
  }
  // Only perform standalone ActionSet attachment for apps that never create
  // their own OpenXR ActionSets (e.g., cockpit/gamepad sims), and wait long
  // enough so slow-booting VR mods are never hijacked during startup.
  if (mEndFrameCount < 120) {
    return;
  }
  EnsureManipActionsCreated(mXRInstance);
  if (!gManipActionSet) {
    return;
  }
  this->EnsureOwnActionSpacesCreated();
  SuggestMissingManipBindings(mXRInstance);
  XrSessionActionSetsAttachInfo attachInfo {
    .type = XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO,
    .next = nullptr,
    .countActionSets = 1,
    .actionSets = &gManipActionSet,
  };
  const auto res = mOpenXR->xrAttachSessionActionSets(mSession, &attachInfo);
  std::scoped_lock lock(gHandSpaceMutex);
  gAttachedSessions.insert(XrHandleKey(mSession));
  if (XR_SUCCEEDED(res)) {
    gAnySessionAttached = true;
    gManipAttachedSessions.insert(XrHandleKey(mSession));
    dprint("Attached VDXROVR standalone OpenXR controller ActionSet");
  } else {
    dprint.Warning(
      "Standalone xrAttachSessionActionSets returned {}",
      static_cast<int>(res));
  }
}

std::optional<OpenXRKneeboard::Pose> OpenXRKneeboard::LocateAppHandMountPose(
  const VRFollowMode mode,
  const XrTime displayTime) {
  if (mode != VRFollowMode::LeftHand && mode != VRFollowMode::RightHand) {
    return std::nullopt;
  }
  this->EnsureOwnActionSpacesCreated();
  const size_t idx = (mode == VRFollowMode::LeftHand) ? 0 : 1;
  std::vector<XrSpace> candidates;
  if (mOwnGripSpaces[idx]) {
    candidates.push_back(mOwnGripSpaces[idx]);
  }
  {
    std::scoped_lock lock(gHandSpaceMutex);
    const auto ranked = CollectRankedAppSpacesLocked(
      mSession, idx, true, std::chrono::steady_clock::now());
    candidates.insert(candidates.end(), ranked.begin(), ranked.end());
    if (SameXrHandle(gAppHandSpaces[idx].mSession, mSession) && gAppHandSpaces[idx].mSpace) {
      candidates.push_back(gAppHandSpaces[idx].mSpace);
    }
  }
  constexpr auto kValidFlags =
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
    | XR_SPACE_LOCATION_POSITION_VALID_BIT;
  constexpr auto kTrackedFlags =
    kValidFlags
    | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT
    | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
  std::optional<Pose> fallbackValidPose;
  for (XrSpace sp : candidates) {
    if (!sp) {
      continue;
    }
    XrSpaceLocation loc {.type = XR_TYPE_SPACE_LOCATION};
    if (
      XR_SUCCEEDED(mOpenXR->xrLocateSpace(sp, mLocalSpace, displayTime, &loc))
      && ((loc.locationFlags & kValidFlags) == kValidFlags)) {
      const auto& p = loc.pose.position;
      const auto& o = loc.pose.orientation;
      const Pose located {
        .mPosition = {p.x, p.y, p.z},
        .mOrientation = {o.x, o.y, o.z, o.w},
      };
      if ((loc.locationFlags & kTrackedFlags) == kTrackedFlags) {
        return located;
      }
      if (!fallbackValidPose) {
        fallbackValidPose = located;
      }
    }
  }
  return fallbackValidPose;
}

std::array<OpenXRKneeboard::ControllerInput, 2>
OpenXRKneeboard::BuildControllerInputs(
  const uint8_t preferredHand,
  const XrTime displayTime) {
  this->EnsureOwnActionSpacesCreated();
  std::array<ControllerInput, 2> raw {};
  bool manipAttached = false;
  std::array<std::vector<XrSpace>, 2> rankedAppSpaces {};
  std::array<PassiveControllerSnapshot, 2> passiveStates {};
  {
    std::scoped_lock lock(gHandSpaceMutex);
    manipAttached = gManipAttachedSessions.contains(XrHandleKey(mSession));
    const auto now = std::chrono::steady_clock::now();
    for (size_t i = 0; i < 2; ++i) {
      rankedAppSpaces[i] = CollectRankedAppSpacesLocked(mSession, i, false, now);
      if (SameXrHandle(gAppAimSpaces[i].mSession, mSession) && gAppAimSpaces[i].mSpace) {
        rankedAppSpaces[i].push_back(gAppAimSpaces[i].mSpace);
      }
      if (SameXrHandle(gAppHandSpaces[i].mSession, mSession) && gAppHandSpaces[i].mSpace) {
        rankedAppSpaces[i].push_back(gAppHandSpaces[i].mSpace);
      }
      if ((now - gControllerStates[i].mLastActive) < std::chrono::milliseconds(1500)) {
        passiveStates[i] = {
          .mGripHeld = gControllerStates[i].mGripHeld,
          .mTriggerHeld = gControllerStates[i].mTriggerHeld,
          .mSecondaryHeld = gControllerStates[i].mSecondaryHeld,
          .mMiddleHeld = gControllerStates[i].mMiddleHeld,
          .mThumbstickY = gControllerStates[i].mThumbstickY,
          .mThumbstickX = gControllerStates[i].mThumbstickX,
        };
      }
    }
  }

  const std::array<XrPath, 2> handPaths {gLeftHandPath, gRightHandPath};
  constexpr auto kValidFlags =
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
    | XR_SPACE_LOCATION_POSITION_VALID_BIT;
  constexpr auto kTrackedFlags =
    kValidFlags
    | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT
    | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;

  for (size_t i = 0; i < 2; ++i) {
    auto& out = raw[i];
    out.mHandIndex = static_cast<uint8_t>(i);

    std::vector<XrSpace> candidates;
    candidates.reserve(rankedAppSpaces[i].size() + 2);
    if (mOwnAimSpaces[i]) {
      candidates.push_back(mOwnAimSpaces[i]);
    }
    for (XrSpace sp : rankedAppSpaces[i]) {
      if (!sp) {
        continue;
      }
      const bool dup = std::any_of(
        candidates.begin(), candidates.end(), [&](XrSpace existing) {
          return SameXrHandle(existing, sp);
        });
      if (!dup) {
        candidates.push_back(sp);
      }
    }
    if (mOwnGripSpaces[i]) {
      candidates.push_back(mOwnGripSpaces[i]);
    }

    std::optional<Pose> fallbackValidPose;
    for (XrSpace sp : candidates) {
      if (!sp) {
        continue;
      }
      XrSpaceLocation loc {.type = XR_TYPE_SPACE_LOCATION};
      if (
        XR_SUCCEEDED(
          mOpenXR->xrLocateSpace(sp, mLocalSpace, displayTime, &loc))
        && ((loc.locationFlags & kValidFlags) == kValidFlags)) {
        const auto& p = loc.pose.position;
        const auto& o = loc.pose.orientation;
        const Pose located {
          .mPosition = {p.x, p.y, p.z},
          .mOrientation = {o.x, o.y, o.z, o.w},
        };
        if ((loc.locationFlags & kTrackedFlags) == kTrackedFlags) {
          out.mValid = true;
          out.mAimPose = located;
          break;
        }
        if (!fallbackValidPose) {
          fallbackValidPose = located;
        }
      }
    }
    if (!out.mValid && fallbackValidPose) {
      out.mValid = true;
      out.mAimPose = *fallbackValidPose;
    }
    if (!out.mValid) {
      continue;
    }

    out.mGripHeld = passiveStates[i].mGripHeld;
    out.mTriggerHeld = passiveStates[i].mTriggerHeld;
    out.mSecondaryHeld = passiveStates[i].mSecondaryHeld;
    out.mMiddleHeld = passiveStates[i].mMiddleHeld;
    out.mThumbstickY = passiveStates[i].mThumbstickY;
    out.mThumbstickX = passiveStates[i].mThumbstickX;

    if (manipAttached && handPaths[i] != XR_NULL_PATH) {
      const auto readFloat = [&](XrAction act, float& val) {
        if (!act || !mOpenXR->xrGetActionStateFloat) {
          return;
        }
        XrActionStateGetInfo gi {
          .type = XR_TYPE_ACTION_STATE_GET_INFO,
          .next = nullptr,
          .action = act,
          .subactionPath = handPaths[i],
        };
        XrActionStateFloat st {.type = XR_TYPE_ACTION_STATE_FLOAT};
        if (
          XR_SUCCEEDED(mOpenXR->xrGetActionStateFloat(mSession, &gi, &st))
          && st.isActive) {
          val = st.currentState;
        }
      };
      const auto readBool = [&](XrAction act, bool& val) {
        if (!act || !mOpenXR->xrGetActionStateBoolean) {
          return;
        }
        XrActionStateGetInfo gi {
          .type = XR_TYPE_ACTION_STATE_GET_INFO,
          .next = nullptr,
          .action = act,
          .subactionPath = handPaths[i],
        };
        XrActionStateBoolean st {.type = XR_TYPE_ACTION_STATE_BOOLEAN};
        if (
          XR_SUCCEEDED(mOpenXR->xrGetActionStateBoolean(mSession, &gi, &st))
          && st.isActive && st.currentState == XR_TRUE) {
          val = true;
        }
      };
      const auto readVec2 = [&](XrAction act, float& valX, float& valY) {
        if (!act || !mOpenXR->xrGetActionStateVector2f) {
          return;
        }
        XrActionStateGetInfo gi {
          .type = XR_TYPE_ACTION_STATE_GET_INFO,
          .next = nullptr,
          .action = act,
          .subactionPath = handPaths[i],
        };
        XrActionStateVector2f st {.type = XR_TYPE_ACTION_STATE_VECTOR2F};
        if (
          XR_SUCCEEDED(mOpenXR->xrGetActionStateVector2f(mSession, &gi, &st))
          && st.isActive) {
          if (std::abs(st.currentState.x) > std::abs(valX)) {
            valX = st.currentState.x;
          }
          if (std::abs(st.currentState.y) > std::abs(valY)) {
            valY = st.currentState.y;
          }
        }
      };

      float gripVal = 0.0f;
      readFloat(gManipGripFloatAction, gripVal);
      if (gripVal > 0.50f) {
        out.mGripHeld = true;
      }
      readBool(gManipGripBoolAction, out.mGripHeld);

      float trigVal = 0.0f;
      readFloat(gManipTriggerFloatAction, trigVal);
      if (trigVal > 0.45f) {
        out.mTriggerHeld = true;
      }
      readBool(gManipSelectBoolAction, out.mTriggerHeld);
      readBool(gManipSecondaryBoolAction, out.mSecondaryHeld);
      readBool(gManipMiddleBoolAction, out.mMiddleHeld);

      readVec2(gManipStickVec2Action, out.mThumbstickX, out.mThumbstickY);
      readVec2(gManipTrackpadVec2Action, out.mThumbstickX, out.mThumbstickY);
    }
  }

  const size_t first = preferredHand % 2;
  return {raw[first], raw[1 - first]};
}

XrPosef OpenXRKneeboard::GetViewRelativeXrPosef(
  const VRHeadFollowSettings& follow) {
  const auto matrix =
    Matrix::CreateRotationX(DirectX::XMConvertToRadians(follow.mHeadPitchDeg))
    * Matrix::CreateRotationY(DirectX::XMConvertToRadians(follow.mHeadYawDeg))
    * Matrix::CreateTranslation({
      follow.mHeadOffsetX,
      follow.mHeadOffsetY,
      follow.mHeadOffsetZ,
    });
  const auto q = Quaternion::CreateFromRotationMatrix(matrix);
  const auto p = matrix.Translation();
  return {
    .orientation = {q.x, q.y, q.z, q.w},
    .position = {p.x, p.y, p.z},
  };
}

XrPosef OpenXRKneeboard::GetXrPosef(const Pose& pose) {
  const auto& p = pose.mPosition;
  const auto& o = pose.mOrientation;
  return {
    .orientation = {o.x, o.y, o.z, o.w},
    .position = {p.x, p.y, p.z},
  };
}
const SpriteAtlas& OpenXRKneeboard::GetSpriteAtlas(
  const SHM::Frame& frame) noexcept {
  const auto upscale = this->IsUpscalingEnabled(frame.mConfig);
  uint64_t cacheKey = 14695981039346656037ull;
  auto mixHash = [&cacheKey](const uint64_t v) noexcept {
    cacheKey ^= v;
    cacheKey *= 1099511628211ull;
  };
  mixHash(frame.mConfig.mTextureSize.mWidth);
  mixHash(frame.mConfig.mTextureSize.mHeight);
  mixHash(upscale ? 1ull : 0ull);
  mixHash(frame.mLayers.size());
  for (auto&& sprite : frame.mLayers) {
    mixHash(sprite.mVR.mLocationOnTexture.mSize.mWidth);
    mixHash(sprite.mVR.mLocationOnTexture.mSize.mHeight);
  }
  if (mSpriteAtlas && mSpriteAtlasCacheKey == cacheKey) {
    return *mSpriteAtlas;
  }
  mSpriteAtlasCacheKey = cacheKey;
  constexpr size_t kReservedGizmoAtlasSlots = 5u;
  constexpr size_t kMaxViewAtlasSlots =
    (MaxViewCount > kReservedGizmoAtlasSlots)
      ? (MaxViewCount - kReservedGizmoAtlasSlots)
      : MaxViewCount;
  inplace_vector<PixelSize, MaxViewCount> sizes;
  for (auto&& sprite : frame.mLayers) {
    if (sizes.size() >= kMaxViewAtlasSlots) {
      break;
    }
    sizes.push_back(
      upscale
        ? sprite.mVR.mLocationOnTexture.mSize.ScaledToFit(MaxViewRenderSize)
        : sprite.mVR.mLocationOnTexture.mSize);
  }
  if (sizes.size() < MaxViewCount) {
    mBeamAtlasIndex = static_cast<uint8_t>(sizes.size());
    sizes.push_back({32, 32});
  } else {
    mBeamAtlasIndex.reset();
  }
  if (sizes.size() < MaxViewCount) {
    mDockAtlasIndex = static_cast<uint8_t>(sizes.size());
    sizes.push_back({768, 72});
  } else {
    mDockAtlasIndex.reset();
  }
  if (sizes.size() < MaxViewCount) {
    mChevronAtlasIndex = static_cast<uint8_t>(sizes.size());
    sizes.push_back({128, 32});
  } else {
    mChevronAtlasIndex.reset();
  }
  if (sizes.size() < MaxViewCount) {
    mKeyboardAtlasIndex = static_cast<uint8_t>(sizes.size());
    sizes.push_back({768, 256});
  } else {
    mKeyboardAtlasIndex.reset();
  }
  if (sizes.size() < MaxViewCount) {
    mTabsMenuAtlasIndex = static_cast<uint8_t>(sizes.size());
    sizes.push_back({768, 320});
  } else {
    mTabsMenuAtlasIndex.reset();
  }
  mSpriteAtlas.emplace(sizes);
  return *mSpriteAtlas;
}

template <class T>
static const T* findInXrNextChain(XrStructureType type, const void* next) {
  while (next) {
    auto base = reinterpret_cast<const XrBaseInStructure*>(next);
    if (base->type == type) {
      return reinterpret_cast<const T*>(base);
    }
    next = base->next;
  }
  return nullptr;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateSession(
  XrInstance instance,
  const XrSessionCreateInfo* createInfo,
  XrSession* session) noexcept {
  XrInstanceProperties instanceProps {XR_TYPE_INSTANCE_PROPERTIES};
  Next()->xrGetInstanceProperties(instance, &instanceProps);
  gRuntime.mVersion = instanceProps.runtimeVersion;
  strncpy_s(
    gRuntime.mName,
    sizeof(gRuntime.mName),
    instanceProps.runtimeName,
    XR_MAX_RUNTIME_NAME_SIZE);
  dprint(
    "In xrCreateSession with OpenXR runtime: '{}' v{:#x}",
    gRuntime.mName,
    gRuntime.mVersion);

  const auto ret = Next()->xrCreateSession(instance, createInfo, session);
  if (XR_FAILED(ret)) {
    dprint.Warning("next xrCreateSession failed: {}", xrresult_to_string(ret));
    return ret;
  }
  dprint("Next xrCreateSession succeeded");

  if (gKneeboard) {
    dprint.Warning("Already have a kneeboard, refusing to initialize twice");
    return XR_ERROR_LIMIT_REACHED;
  }

  const auto system = createInfo->systemId;

  auto d3d11 = findInXrNextChain<XrGraphicsBindingD3D11KHR>(
    XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, createInfo->next);
  if (d3d11 && d3d11->device) {
    gKneeboard = new OpenXRD3D11Kneeboard(
      instance, system, *session, gRuntime, Next(), *d3d11);
    return ret;
  }
  auto d3d12 = findInXrNextChain<XrGraphicsBindingD3D12KHR>(
    XR_TYPE_GRAPHICS_BINDING_D3D12_KHR, createInfo->next);
  if (d3d12 && d3d12->device) {
    gKneeboard = new OpenXRD3D12Kneeboard(
      instance, system, *session, gRuntime, Next(), *d3d12);
    return ret;
  }

  auto vk = findInXrNextChain<XrGraphicsBindingVulkan2KHR>(
    XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR, createInfo->next);
  if (vk) {
    switch (const auto s = VulkanXRState().Get()) {
      case VulkanXRStates::NoVKEnable2:
        dprint.Warning(
          "Got an XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR, but "
          "XR_KHR_vulkan_enable2 instance/device creation functions were not "
          "used; unsupported");
        return ret;
      case VulkanXRStates::VKEnable2Instance:
        dprint.Warning(
          "XR_KHR_vulkan_enable2 was used for instance creation, "
          "but not device; unsupported");
        return ret;
      case VulkanXRStates::VKEnable2InstanceAndDevice:
        dprint(
          "GOOD: XR_KHR_vulkan_enable2 used for instance and device "
          "creation");
        break;
      default:
        dprint.Error("Unrecognized VulkanXRState: {}", std::to_underlying(s));
        VDXROVR_BREAK;
        return ret;
    }
    if (!gPFN_vkGetInstanceProcAddr) {
      dprint(
        "Found Vulkan, don't have an explicit vkGetInstanceProcAddr; "
        "looking "
        "for system library.");
      if (LibVulkan()) {
        gPFN_vkGetInstanceProcAddr = std::bit_cast<PFN_vkGetInstanceProcAddr>(
          GetProcAddress(LibVulkan(), "vkGetInstanceProcAddr"));
      }
      if (gPFN_vkGetInstanceProcAddr) {
        dprint("Found usable system vkGetInstanceProcAddr");
      } else {
        dprint("Didn't find usable system vkGetInstanceProcAddr");
        return ret;
      }
    }
    if (!vk->device) {
      dprint("Found Vulkan, but did not find a device");
      return ret;
    }
    if (!gVKAllocator) {
      dprint("Launching Vulkan without a specified allocator");
    }

    gKneeboard = new OpenXRVulkanKneeboard(
      instance,
      system,
      *session,
      gRuntime,
      Next(),
      *vk,
      gVKAllocator,
      gPFN_vkGetInstanceProcAddr);
    return ret;
  }

  dprint.Warning("Unsupported graphics API");
  for (auto next = reinterpret_cast<const XrBaseInStructure*>(createInfo); next;
       next = next->next) {
    switch (next->type) {
#define XR_TYPE_CASE(enum_name, value) \
  case enum_name: \
    dprint("xrCreateSession next chain: {}", #enum_name); \
    break;
      XR_LIST_ENUM_XrStructureType(XR_TYPE_CASE);
#undef XR_TYPE_CASE
      default:
        dprint(
          "xrCreateSession next chain: {}", std::to_underlying(next->type));
    }
  }

  return ret;
}

// Provided by XR_KHR_vulkan_enable2
XRAPI_ATTR XrResult XRAPI_CALL xrCreateVulkanInstanceKHR(
  XrInstance instance,
  const XrVulkanInstanceCreateInfoKHR* origCreateInfo,
  VkInstance* vulkanInstance,
  VkResult* vulkanResult) {
  dprint("{}()", __FUNCTION__);

  const OpenXRVulkanKneeboard::VkInstanceCreateInfo vkCreateInfo(
    *origCreateInfo->vulkanCreateInfo);

  auto createInfo = *origCreateInfo;
  createInfo.vulkanCreateInfo = &vkCreateInfo;

  const auto ret = Next()->xrCreateVulkanInstanceKHR(
    instance, &createInfo, vulkanInstance, vulkanResult);

  if (createInfo.pfnGetInstanceProcAddr) {
    gPFN_vkGetInstanceProcAddr = createInfo.pfnGetInstanceProcAddr;
  }
  if (createInfo.vulkanAllocator) {
    gVKAllocator = createInfo.vulkanAllocator;
  }

  VulkanXRState()
    .Transition<
      VulkanXRStates::NoVKEnable2,
      VulkanXRStates::VKEnable2Instance>();

  return ret;
}

// Provided by XR_KHR_vulkan_enable2
XRAPI_ATTR XrResult XRAPI_CALL xrCreateVulkanDeviceKHR(
  XrInstance instance,
  const XrVulkanDeviceCreateInfoKHR* origCreateInfo,
  VkDevice* vulkanDevice,
  VkResult* vulkanResult) {
  dprint("{}()", __FUNCTION__);

  const OpenXRVulkanKneeboard::VkDeviceCreateInfo vkCreateInfo(
    *origCreateInfo->vulkanCreateInfo);

  auto createInfo = *origCreateInfo;
  createInfo.vulkanCreateInfo = &vkCreateInfo;
  const auto ret = Next()->xrCreateVulkanDeviceKHR(
    instance, &createInfo, vulkanDevice, vulkanResult);
  if (XR_FAILED(ret)) {
    return ret;
  }

  if (createInfo.pfnGetInstanceProcAddr) {
    gPFN_vkGetInstanceProcAddr = createInfo.pfnGetInstanceProcAddr;
  }
  if (createInfo.vulkanAllocator) {
    gVKAllocator = createInfo.vulkanAllocator;
  }

  VulkanXRState()
    .Transition<
      VulkanXRStates::VKEnable2Instance,
      VulkanXRStates::VKEnable2InstanceAndDevice>();

  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateActionSet(
  XrInstance instance,
  const XrActionSetCreateInfo* createInfo,
  XrActionSet* actionSet) {
  const auto ret = Next()->xrCreateActionSet(instance, createInfo, actionSet);
  if (
    XR_SUCCEEDED(ret) && createInfo
    && (!gXRInstance || SameXrHandle(instance, gXRInstance))) {
    std::scoped_lock lock(gHandSpaceMutex);
    gGameCreatedAnyActionSet = true;
    if (createInfo->priority < gMinGameActionSetPriority) {
      gMinGameActionSetPriority = createInfo->priority;
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrLocateSpace(
  XrSpace space,
  XrSpace baseSpace,
  XrTime time,
  XrSpaceLocation* location) {
  const auto ret = Next()->xrLocateSpace(space, baseSpace, time, location);
  if (XR_SUCCEEDED(ret) && location) {
    constexpr auto kValidFlags =
      XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
      | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    if ((location->locationFlags & kValidFlags) == kValidFlags) {
      std::scoped_lock lock(gHandSpaceMutex);
      for (auto& entry : gTrackedActionSpaces) {
        if (SameXrHandle(entry.mSpace, space)) {
          entry.mLastLocatedActive = std::chrono::steady_clock::now();
          break;
        }
      }
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateAction(
  XrActionSet actionSet,
  const XrActionCreateInfo* createInfo,
  XrAction* action) {
  const auto ret = Next()->xrCreateAction(actionSet, createInfo, action);
  if (XR_SUCCEEDED(ret) && action && createInfo) {
    const std::string_view actionName {
      createInfo->actionName,
      strnlen_s(createInfo->actionName, XR_MAX_ACTION_NAME_SIZE)};
    bool hasLeft = false;
    bool hasRight = false;
    for (uint32_t i = 0; i < createInfo->countSubactionPaths; ++i) {
      if (createInfo->subactionPaths[i] == gLeftHandPath) {
        hasLeft = true;
      } else if (createInfo->subactionPaths[i] == gRightHandPath) {
        hasRight = true;
      }
    }
    if (!hasLeft && !hasRight) {
      if (ContainsCaseInsensitive(actionName, "left")) {
        hasLeft = true;
      } else if (ContainsCaseInsensitive(actionName, "right")) {
        hasRight = true;
      }
    }

    if (createInfo->actionType == XR_ACTION_TYPE_POSE_INPUT) {
      PoseActionInfo info {.mHasLeft = hasLeft, .mHasRight = hasRight};
      if (ContainsCaseInsensitive(actionName, "grip")) {
        info.mScore = 2;
      } else if (
        ContainsCaseInsensitive(actionName, "hand")
        || ContainsCaseInsensitive(actionName, "wrist")) {
        info.mScore = 1;
      }
      if (
        ContainsCaseInsensitive(actionName, "aim")
        || ContainsCaseInsensitive(actionName, "pointer")) {
        info.mAimScore = 3;
      } else {
        info.mAimScore = info.mScore;
      }
      // Track ALL pose actions even when hand is not named at creation time;
      // SnoopGameSuggestedBindings or xrCreateActionSpace subactionPath will
      // bind the hand later.
      std::scoped_lock lock(gHandSpaceMutex);
      auto& existing = gPoseActions[XrHandleKey(*action)];
      if (!existing.mFromBinding) {
        existing = info;
      }
    } else if (
      createInfo->actionType == XR_ACTION_TYPE_BOOLEAN_INPUT
      || createInfo->actionType == XR_ACTION_TYPE_FLOAT_INPUT) {
      ManipActionKind kind = ManipActionKind::None;
      const bool isTouchOrFace =
        ContainsCaseInsensitive(actionName, "touch")
        || ContainsCaseInsensitive(actionName, "system");
      if (!isTouchOrFace) {
        if (
          ContainsCaseInsensitive(actionName, "grip")
          || ContainsCaseInsensitive(actionName, "squeeze")
          || ContainsCaseInsensitive(actionName, "grasp")) {
          kind = ManipActionKind::Grip;
        } else if (
          ContainsCaseInsensitive(actionName, "secondary")
          || ContainsCaseInsensitive(actionName, "button_b")
          || ContainsCaseInsensitive(actionName, "button_y")) {
          kind = ManipActionKind::Secondary;
        } else if (
          ContainsCaseInsensitive(actionName, "thumbstick_click")
          || ContainsCaseInsensitive(actionName, "trackpad_click")
          || ContainsCaseInsensitive(actionName, "middle")) {
          kind = ManipActionKind::Middle;
        } else if (
          ContainsCaseInsensitive(actionName, "trigger")
          || ContainsCaseInsensitive(actionName, "select")
          || ContainsCaseInsensitive(actionName, "pinch")) {
          kind = ManipActionKind::Trigger;
        }
      }
      if (kind != ManipActionKind::None) {
        std::scoped_lock lock(gHandSpaceMutex);
        auto& existing = gManipActions[XrHandleKey(*action)];
        if (!existing.mFromBinding) {
          existing = {
            .mKind = kind,
            .mHasLeft = hasLeft,
            .mHasRight = hasRight,
            .mFromBinding = false,
          };
        }
      }
    } else if (createInfo->actionType == XR_ACTION_TYPE_VECTOR2F_INPUT) {
      if (
        ContainsCaseInsensitive(actionName, "thumbstick")
        || ContainsCaseInsensitive(actionName, "joystick")
        || ContainsCaseInsensitive(actionName, "stick")
        || ContainsCaseInsensitive(actionName, "trackpad")) {
        std::scoped_lock lock(gHandSpaceMutex);
        gManipActions[XrHandleKey(*action)] = {
          .mKind = ManipActionKind::Thumbstick,
          .mHasLeft = hasLeft,
          .mHasRight = hasRight,
        };
      }
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyAction(XrAction action) {
  {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t actKey = XrHandleKey(action);
    gPoseActions.erase(actKey);
    gManipActions.erase(actKey);
    for (auto& st : gControllerStates) {
      st.mPressedGripActions.erase(actKey);
      st.mPressedTriggerActions.erase(actKey);
      st.mPressedSecondaryActions.erase(actKey);
      st.mPressedMiddleActions.erase(actKey);
      st.mGripHeld = !st.mPressedGripActions.empty();
      st.mTriggerHeld = !st.mPressedTriggerActions.empty();
      st.mSecondaryHeld = !st.mPressedSecondaryActions.empty();
      st.mMiddleHeld = !st.mPressedMiddleActions.empty();
    }
  }
  return Next()->xrDestroyAction(action);
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateActionSpace(
  XrSession session,
  const XrActionSpaceCreateInfo* createInfo,
  XrSpace* space) {
  const auto ret = Next()->xrCreateActionSpace(session, createInfo, space);
  if (XR_SUCCEEDED(ret) && space && createInfo) {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t actKey = XrHandleKey(createInfo->action);
    gTrackedActionSpaces.push_back({
      .mSession = session,
      .mActionKey = actKey,
      .mSubactionPath = createInfo->subactionPath,
      .mSpace = *space,
      .mCreationOrder = ++gNextActionSpaceOrder,
    });
    RecomputeAppSpacesLocked();
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySpace(XrSpace space) {
  {
    std::scoped_lock lock(gHandSpaceMutex);
    std::erase_if(gTrackedActionSpaces, [&](const TrackedActionSpace& entry) {
      return SameXrHandle(entry.mSpace, space);
    });
    for (auto& slot : gAppHandSpaces) {
      if (SameXrHandle(slot.mSpace, space)) {
        slot = {};
      }
    }
    for (auto& slot : gAppAimSpaces) {
      if (SameXrHandle(slot.mSpace, space)) {
        slot = {};
      }
    }
    RecomputeAppSpacesLocked();
  }
  return Next()->xrDestroySpace(space);
}

XRAPI_ATTR XrResult XRAPI_CALL xrSuggestInteractionProfileBindings(
  XrInstance instance,
  const XrInteractionProfileSuggestedBinding* suggestedBindings) {
  if (!suggestedBindings) {
    return Next()->xrSuggestInteractionProfileBindings(
      instance, suggestedBindings);
  }
  SnoopGameSuggestedBindings(instance, suggestedBindings);
  EnsureManipActionsCreated(instance);

  if (
    gManipActionSet
    && (!gXRInstance || SameXrHandle(instance, gXRInstance))) {
    auto extra = GetManipBindingsForProfilePath(
      instance, suggestedBindings->interactionProfile);
    if (extra.empty()) {
      extra = MirrorGameBindingsForManip(instance, suggestedBindings);
    }
    if (!extra.empty()) {
      const auto tryMerged = [&](const std::vector<XrActionSuggestedBinding>& add) -> XrResult {
        if (add.empty()) {
          return XR_ERROR_PATH_UNSUPPORTED;
        }
        std::vector<XrActionSuggestedBinding> merged;
        merged.reserve(suggestedBindings->countSuggestedBindings + add.size());
        for (uint32_t i = 0; i < suggestedBindings->countSuggestedBindings; ++i) {
          merged.push_back(suggestedBindings->suggestedBindings[i]);
        }
        merged.insert(merged.end(), add.begin(), add.end());
        auto modified = *suggestedBindings;
        modified.countSuggestedBindings = static_cast<uint32_t>(merged.size());
        modified.suggestedBindings = merged.data();
        return Next()->xrSuggestInteractionProfileBindings(instance, &modified);
      };

      XrResult res = tryMerged(extra);
      if (XR_FAILED(res)) {
        const auto coreOnly = FilterCoreManipBindings(extra, false);
        if (!coreOnly.empty() && coreOnly.size() < extra.size()) {
          res = tryMerged(coreOnly);
        }
      }
      if (XR_FAILED(res)) {
        const auto minimalOnly = FilterCoreManipBindings(extra, true);
        if (!minimalOnly.empty()) {
          res = tryMerged(minimalOnly);
        }
      }
      if (XR_SUCCEEDED(res)) {
        std::scoped_lock lock(gHandSpaceMutex);
        gGameSuggestedProfiles.insert(suggestedBindings->interactionProfile);
        return res;
      }
      dprint.Warning(
        "Merged xrSuggestInteractionProfileBindings failed ({}); retrying "
        "application bindings alone",
        static_cast<int>(res));
    }
  }
  return Next()->xrSuggestInteractionProfileBindings(
    instance, suggestedBindings);
}

XRAPI_ATTR XrResult XRAPI_CALL xrAttachSessionActionSets(
  XrSession session,
  const XrSessionActionSetsAttachInfo* attachInfo) {
  if (!attachInfo) {
    return Next()->xrAttachSessionActionSets(session, attachInfo);
  }
  EnsureManipActionsCreated(gXRInstance);
  SuggestMissingManipBindings(gXRInstance);
  if (gManipActionSet) {
    std::vector<XrActionSet> sets;
    sets.reserve(attachInfo->countActionSets + 1);
    bool hasOurs = false;
    for (uint32_t i = 0; i < attachInfo->countActionSets; ++i) {
      sets.push_back(attachInfo->actionSets[i]);
      if (SameXrHandle(attachInfo->actionSets[i], gManipActionSet)) {
        hasOurs = true;
      }
    }
    if (!hasOurs) {
      sets.push_back(gManipActionSet);
    }
    auto modified = *attachInfo;
    modified.countActionSets = static_cast<uint32_t>(sets.size());
    modified.actionSets = sets.data();
    const auto res = Next()->xrAttachSessionActionSets(session, &modified);
    if (XR_SUCCEEDED(res)) {
      std::scoped_lock lock(gHandSpaceMutex);
      gAnySessionAttached = true;
      gAttachedSessions.insert(XrHandleKey(session));
      gManipAttachedSessions.insert(XrHandleKey(session));
      return res;
    }
    dprint.Warning(
      "Merged xrAttachSessionActionSets failed ({}); retrying app sets",
      static_cast<int>(res));
  }
  const auto res = Next()->xrAttachSessionActionSets(session, attachInfo);
  if (XR_SUCCEEDED(res)) {
    std::scoped_lock lock(gHandSpaceMutex);
    gAnySessionAttached = true;
    gAttachedSessions.insert(XrHandleKey(session));
  }
  return res;
}

XRAPI_ATTR XrResult XRAPI_CALL xrSyncActions(
  XrSession session,
  const XrActionsSyncInfo* syncInfo) {
  if (!syncInfo) {
    return Next()->xrSyncActions(session, syncInfo);
  }
  bool attachManip = false;
  {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t sessKey = XrHandleKey(session);
    gLastGameSyncTime[sessKey] = std::chrono::steady_clock::now();
    attachManip = gManipAttachedSessions.contains(sessKey)
      && !gManipSyncFallbackSessions.contains(sessKey);
  }
  if (attachManip && gManipActionSet) {
    std::vector<XrActiveActionSet> activeSets;
    activeSets.reserve(syncInfo->countActiveActionSets + 1);
    bool hasOurs = false;
    for (uint32_t i = 0; i < syncInfo->countActiveActionSets; ++i) {
      activeSets.push_back(syncInfo->activeActionSets[i]);
      if (SameXrHandle(syncInfo->activeActionSets[i].actionSet, gManipActionSet)) {
        hasOurs = true;
      }
    }
    if (!hasOurs) {
      activeSets.push_back({gManipActionSet, XR_NULL_PATH});
    }
    auto modified = *syncInfo;
    modified.countActiveActionSets = static_cast<uint32_t>(activeSets.size());
    modified.activeActionSets = activeSets.data();
    const auto res = Next()->xrSyncActions(session, &modified);
    if (XR_SUCCEEDED(res)) {
      if (res == XR_SUCCESS) {
        std::scoped_lock lock(gHandSpaceMutex);
        gSyncedManipThisFrame[XrHandleKey(session)] = true;
      }
      return res;
    }
    dprint.Warning(
      "Merged xrSyncActions failed ({}); retrying application action sets alone",
      static_cast<int>(res));
    if (syncInfo->next == nullptr) {
      std::scoped_lock lock(gHandSpaceMutex);
      gManipSyncFallbackSessions.insert(XrHandleKey(session));
    }
  }
  return Next()->xrSyncActions(session, syncInfo);
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySession(XrSession session) {
  if (gKneeboard && SameXrHandle(gKneeboard->GetSession(), session)) {
    delete gKneeboard;
    gKneeboard = nullptr;
  }
  {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t sessKey = XrHandleKey(session);
    gAttachedSessions.erase(sessKey);
    gManipAttachedSessions.erase(sessKey);
    gSyncedManipThisFrame.erase(sessKey);
    gLastGameSyncTime.erase(sessKey);
    gManipSyncFallbackSessions.erase(sessKey);
    std::erase_if(gTrackedActionSpaces, [&](const TrackedActionSpace& entry) {
      return SameXrHandle(entry.mSession, session);
    });
    for (auto& slot : gAppHandSpaces) {
      if (SameXrHandle(slot.mSession, session)) {
        slot = {};
      }
    }
    for (auto& slot : gAppAimSpaces) {
      if (SameXrHandle(slot.mSession, session)) {
        slot = {};
      }
    }
  }
  return Next()->xrDestroySession(session);
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyInstance(XrInstance instance) {
  const bool isPrimary = (!gXRInstance) || SameXrHandle(instance, gXRInstance);
  if (isPrimary) {
    delete gKneeboard;
    gKneeboard = nullptr;
    {
      std::scoped_lock lock(gHandSpaceMutex);
      DestroyManipActions();
      gPoseActions.clear();
      gManipActions.clear();
      gTrackedActionSpaces.clear();
      gAppHandSpaces = {};
      gAppAimSpaces = {};
      gControllerStates = {};
    }
    gXRInstance = XR_NULL_HANDLE;
    gLeftHandPath = XR_NULL_PATH;
    gRightHandPath = XR_NULL_PATH;
  }
  return Next()->xrDestroyInstance(instance);
}

static uint8_t ResolveActionHandMask(
  const XrActionStateGetInfo* getInfo,
  const ManipActionInfo& info) {
  if (gLeftHandPath != XR_NULL_PATH && getInfo->subactionPath == gLeftHandPath) {
    return 0x1u;
  }
  if (
    gRightHandPath != XR_NULL_PATH
    && getInfo->subactionPath == gRightHandPath) {
    return 0x2u;
  }
  if (info.mHasLeft && !info.mHasRight) {
    return 0x1u;
  }
  if (info.mHasRight && !info.mHasLeft) {
    return 0x2u;
  }
  if (info.mHasLeft && info.mHasRight) {
    return 0x3u;
  }
  return 0x2u;
}

static void UpdatePassiveButtonActionLocked(
  ControllerActionCache& st,
  const ManipActionKind kind,
  const uint64_t actionKey,
  const bool pressed) {
  auto updateSet = [&](std::unordered_set<uint64_t>& activeSet, bool& flag) {
    if (pressed) {
      activeSet.insert(actionKey);
    } else {
      activeSet.erase(actionKey);
    }
    flag = !activeSet.empty();
  };
  if (kind == ManipActionKind::Grip) {
    updateSet(st.mPressedGripActions, st.mGripHeld);
  } else if (kind == ManipActionKind::Trigger) {
    updateSet(st.mPressedTriggerActions, st.mTriggerHeld);
  } else if (kind == ManipActionKind::Secondary) {
    updateSet(st.mPressedSecondaryActions, st.mSecondaryHeld);
  } else if (kind == ManipActionKind::Middle) {
    updateSet(st.mPressedMiddleActions, st.mMiddleHeld);
  }
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateBoolean(
  XrSession session,
  const XrActionStateGetInfo* getInfo,
  XrActionStateBoolean* state) {
  const auto ret = Next()->xrGetActionStateBoolean(session, getInfo, state);
  if (XR_SUCCEEDED(ret) && getInfo && state) {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t actKey = XrHandleKey(getInfo->action);
    if (const auto it = gManipActions.find(actKey);
        it != gManipActions.end()) {
      const uint8_t mask = ResolveActionHandMask(getInfo, it->second);
      const bool pressed = state->isActive && (state->currentState == XR_TRUE);
      const auto now = std::chrono::steady_clock::now();
      for (int hand = 0; hand < 2; ++hand) {
        if ((mask & (1u << hand)) == 0u) {
          continue;
        }
        auto& st = gControllerStates[hand];
        if (state->isActive) {
          st.mLastActive = now;
        }
        UpdatePassiveButtonActionLocked(st, it->second.mKind, actKey, pressed);
      }
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateFloat(
  XrSession session,
  const XrActionStateGetInfo* getInfo,
  XrActionStateFloat* state) {
  const auto ret = Next()->xrGetActionStateFloat(session, getInfo, state);
  if (XR_SUCCEEDED(ret) && getInfo && state) {
    std::scoped_lock lock(gHandSpaceMutex);
    const uint64_t actKey = XrHandleKey(getInfo->action);
    if (const auto it = gManipActions.find(actKey);
        it != gManipActions.end()) {
      const uint8_t mask = ResolveActionHandMask(getInfo, it->second);
      const float thresh = (it->second.mKind == ManipActionKind::Trigger) ? 0.45f : 0.50f;
      const bool pressed = state->isActive && (state->currentState > thresh);
      const auto now = std::chrono::steady_clock::now();
      for (int hand = 0; hand < 2; ++hand) {
        if ((mask & (1u << hand)) == 0u) {
          continue;
        }
        auto& st = gControllerStates[hand];
        if (state->isActive) {
          st.mLastActive = now;
        }
        UpdatePassiveButtonActionLocked(st, it->second.mKind, actKey, pressed);
      }
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetActionStateVector2f(
  XrSession session,
  const XrActionStateGetInfo* getInfo,
  XrActionStateVector2f* state) {
  const auto ret = Next()->xrGetActionStateVector2f(session, getInfo, state);
  if (XR_SUCCEEDED(ret) && getInfo && state && state->isActive) {
    std::scoped_lock lock(gHandSpaceMutex);
    if (const auto it = gManipActions.find(XrHandleKey(getInfo->action));
        it != gManipActions.end()) {
      if (it->second.mKind == ManipActionKind::Thumbstick) {
        const uint8_t mask = ResolveActionHandMask(getInfo, it->second);
        const auto now = std::chrono::steady_clock::now();
        for (int hand = 0; hand < 2; ++hand) {
          if ((mask & (1u << hand)) == 0u) {
            continue;
          }
          auto& st = gControllerStates[hand];
          st.mLastActive = now;
          st.mThumbstickX = state->currentState.x;
          st.mThumbstickY = state->currentState.y;
        }
      }
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateSwapchain(
  XrSession session,
  const XrSwapchainCreateInfo* createInfo,
  XrSwapchain* swapchain) noexcept {
  XrResult ret = XR_ERROR_INITIALIZATION_FAILED;
  XrSwapchainCreateInfo effectiveInfo {};
  const XrSwapchainCreateInfo* usedInfo = createInfo;
  if (
    createInfo
    && (createInfo->createFlags & XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT) == 0u
    && ((createInfo->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0u
        || (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) != 0u)
    && (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT) == 0u) {
    effectiveInfo = *createInfo;
    effectiveInfo.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT;
    ret = Next()->xrCreateSwapchain(session, &effectiveInfo, swapchain);
    if (XR_SUCCEEDED(ret)) {
      usedInfo = &effectiveInfo;
    } else {
      ret = Next()->xrCreateSwapchain(session, createInfo, swapchain);
      usedInfo = createInfo;
    }
  } else {
    ret = Next()->xrCreateSwapchain(session, createInfo, swapchain);
  }
  if (XR_SUCCEEDED(ret) && usedInfo && swapchain && gKneeboard) {
    try {
      gKneeboard->OnAppSwapchainCreated(*swapchain, *usedInfo);
    } catch (...) {
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL
xrDestroySwapchain(XrSwapchain swapchain) noexcept {
  if (gKneeboard) {
    try {
      gKneeboard->OnAppSwapchainDestroyed(swapchain);
    } catch (...) {
    }
  }
  return Next()->xrDestroySwapchain(swapchain);
}

XRAPI_ATTR XrResult XRAPI_CALL xrAcquireSwapchainImage(
  XrSwapchain swapchain,
  const XrSwapchainImageAcquireInfo* acquireInfo,
  uint32_t* index) noexcept {
  const auto ret = Next()->xrAcquireSwapchainImage(swapchain, acquireInfo, index);
  if (XR_SUCCEEDED(ret) && index && gKneeboard) {
    try {
      gKneeboard->OnAppSwapchainImageAcquired(swapchain, *index);
    } catch (...) {
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL xrReleaseSwapchainImage(
  XrSwapchain swapchain,
  const XrSwapchainImageReleaseInfo* releaseInfo) noexcept {
  const auto ret = Next()->xrReleaseSwapchainImage(swapchain, releaseInfo);
  if (XR_SUCCEEDED(ret) && gKneeboard) {
    try {
      gKneeboard->OnAppSwapchainImageReleased(swapchain);
    } catch (...) {
    }
  }
  return ret;
}

XRAPI_ATTR XrResult XRAPI_CALL
xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) noexcept {
  if (gKneeboard) {
    return gKneeboard->xrEndFrame(session, frameEndInfo);
  }
  return Next()->xrEndFrame(session, frameEndInfo);
}

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateApiLayerProperties(
  uint32_t propertyCapacityInput,
  uint32_t* propertyCountOutput,
  XrApiLayerProperties* properties) {
  // We only return our own properties per spec:
  // https://registry.khronos.org/OpenXR/specs/1.0/loader.html#api-layer-conventions-and-rules

  *propertyCountOutput = 1;
  if (propertyCapacityInput == 0) {
    // Do not return XR_ERROR_SIZE_SUFFICIENT for 0, per
    // https://registry.khronos.org/OpenXR/specs/1.0/html/xrspec.html#buffer-size-parameters
    return XR_SUCCESS;
  }

  if (properties->type != XR_TYPE_API_LAYER_PROPERTIES) {
    return XR_ERROR_VALIDATION_FAILURE;
  }

  memset(properties->layerName, 0, std::size(properties->layerName));
  memcpy_s(
    properties->layerName,
    std::size(properties->layerName),
    OpenXRApiLayerName.data(),
    OpenXRApiLayerName.size());

  properties->specVersion = XR_CURRENT_API_VERSION;

  properties->layerVersion = Version::OpenXRApiLayerImplementationVersion;

  memcpy_s(
    properties->description,
    std::size(properties->description),
    OpenXRApiLayerDescription.data(),
    OpenXRApiLayerDescription.size());

  return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateInstanceExtensionProperties(
  const char* layerName,
  uint32_t propertyCapacityInput,
  uint32_t* propertyCountOutput,
  XrExtensionProperties* properties) {
  // This is installed as an implicit layer; for behavior spec, see:
  // https://registry.khronos.org/OpenXR/specs/1.0/loader.html#api-layer-conventions-and-rules
  if (layerName && layerName == OpenXRApiLayerName) {
    *propertyCountOutput = 0;
    // We don't implement any instance extensions
    return XR_SUCCESS;
  }

  // As we don't implement any extensions, just delegate to the runtime or next
  // layer.
  if (Next() && Next()->xrEnumerateInstanceExtensionProperties) {
    return Next()->xrEnumerateInstanceExtensionProperties(
      layerName, propertyCapacityInput, propertyCountOutput, properties);
  }

  if (layerName) {
    // If layerName is non-null and not our layer, it should be an earlier
    // layer, or we should have a `next`
    return XR_ERROR_API_LAYER_NOT_PRESENT;
  }

  // for NULL layerName, we append our list to the next; as we have none, that
  // just means we have 0 again
  *propertyCountOutput = 0;
  return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProcAddr(
  XrInstance instance,
  const char* name_cstr,
  PFN_xrVoidFunction* function) {
  const std::string_view name {name_cstr};

#define HOOK_FUNC(x) \
  if (name == #x) { \
    *function = reinterpret_cast<PFN_xrVoidFunction>(&x); \
    return XR_SUCCESS; \
  }
#define HOOK_EXT_FUNC(ext, func) \
  if (name == #func) { \
    if (gHave##ext) [[likely]] { \
      *function = reinterpret_cast<PFN_xrVoidFunction>(&func); \
      return XR_SUCCESS; \
    } \
    return XR_ERROR_FUNCTION_UNSUPPORTED; \
  }
  VDXROVR_HOOKED_OPENXR_FUNCS(HOOK_FUNC, HOOK_EXT_FUNC)
#undef HOOK_FUNC
#undef HOOK_EXT_FUNC

  if (name == "xrEnumerateApiLayerProperties") {
    *function =
      reinterpret_cast<PFN_xrVoidFunction>(&xrEnumerateApiLayerProperties);
    return XR_SUCCESS;
  }

  if (name == "xrEnumerateInstanceExtensionProperties") {
    *function = reinterpret_cast<PFN_xrVoidFunction>(
      &xrEnumerateInstanceExtensionProperties);
    return XR_SUCCESS;
  }

  if (const auto next = Next().get()) {
    return next->xrGetInstanceProcAddr(instance, name_cstr, function);
  }

  dprint(
    "Unsupported OpenXR call '{}' with instance {:#018x} and no next",
    name,
    std::bit_cast<uint64_t>(instance));
  return XR_ERROR_FUNCTION_UNSUPPORTED;
}

static std::string_view BoundedStringView(
  char const* p,
  const std::size_t maxLength) {
  return {p, strnlen_s(p, maxLength)};
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateApiLayerInstance(
  const XrInstanceCreateInfo* info,
  const struct XrApiLayerCreateInfo* layerInfo,
  XrInstance* instance) {
  dprint(
    "{} - Application `{}` (v{}), engine `{}` (v{})",
    __FUNCTION__,
    BoundedStringView(
      info->applicationInfo.applicationName, XR_MAX_APPLICATION_NAME_SIZE),
    info->applicationInfo.applicationVersion,
    BoundedStringView(
      info->applicationInfo.engineName, XR_MAX_ENGINE_NAME_SIZE),
    info->applicationInfo.engineVersion);
  // TODO: check version fields etc in layerInfo
  constexpr std::string_view kHandTrackingDataSourceExt {
    "XR_EXT_hand_tracking_data_source"};
  bool hasHandTrackingExt = false;
  bool hasDataSourceExt = false;
  std::vector<const char*> requestedExts;
  requestedExts.reserve(info->enabledExtensionCount + 2);
  for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
    requestedExts.push_back(info->enabledExtensionNames[i]);
    const std::string_view extName {info->enabledExtensionNames[i]};
    if (extName == XR_EXT_HAND_TRACKING_EXTENSION_NAME) {
      hasHandTrackingExt = true;
    } else if (extName == kHandTrackingDataSourceExt) {
      hasDataSourceExt = true;
    }
  }

  // Query supported runtime extensions BEFORE calling nextCreateApiLayerInstance
  // so we NEVER call nextCreateApiLayerInstance more than once (retrying breaks
  // VDXR and stacked OpenXR API layers).
  bool runtimeSupportsHandTracking = hasHandTrackingExt;
  bool runtimeSupportsDataSource = hasDataSourceExt;
  if (
    (!hasHandTrackingExt || !hasDataSourceExt)
    && layerInfo && layerInfo->nextInfo
    && layerInfo->nextInfo->nextGetInstanceProcAddr) {
    PFN_xrEnumerateInstanceExtensionProperties enumExtFn = nullptr;
    if (
      XR_SUCCEEDED(layerInfo->nextInfo->nextGetInstanceProcAddr(
        XR_NULL_HANDLE,
        "xrEnumerateInstanceExtensionProperties",
        reinterpret_cast<PFN_xrVoidFunction*>(&enumExtFn)))
      && enumExtFn) {
      uint32_t extCount = 0u;
      if (
        XR_SUCCEEDED(enumExtFn(nullptr, 0u, &extCount, nullptr))
        && extCount > 0u) {
        std::vector<XrExtensionProperties> props(
          extCount,
          XrExtensionProperties {.type = XR_TYPE_EXTENSION_PROPERTIES});
        if (XR_SUCCEEDED(enumExtFn(nullptr, extCount, &extCount, props.data()))) {
          for (uint32_t i = 0; i < extCount; ++i) {
            const std::string_view extName {props[i].extensionName};
            if (extName == XR_EXT_HAND_TRACKING_EXTENSION_NAME) {
              runtimeSupportsHandTracking = true;
            } else if (extName == kHandTrackingDataSourceExt) {
              runtimeSupportsDataSource = true;
            }
          }
        }
      }
    }
  }

  auto finalExts = requestedExts;
  bool enabledDataSource = hasDataSourceExt;
  if (!hasHandTrackingExt && runtimeSupportsHandTracking) {
    finalExts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
  }
  if (
    !hasDataSourceExt && runtimeSupportsDataSource
    && (hasHandTrackingExt || runtimeSupportsHandTracking)) {
    finalExts.push_back(kHandTrackingDataSourceExt.data());
    enabledDataSource = true;
  }

  XrApiLayerCreateInfo nextLayerInfo = *layerInfo;
  nextLayerInfo.nextInfo = layerInfo->nextInfo->next;
  auto modifiedInfo = *info;
  modifiedInfo.enabledExtensionCount =
    static_cast<uint32_t>(finalExts.size());
  modifiedInfo.enabledExtensionNames = finalExts.data();

  const XrResult nextResult = layerInfo->nextInfo->nextCreateApiLayerInstance(
    (finalExts.size() == info->enabledExtensionCount) ? info : &modifiedInfo,
    &nextLayerInfo,
    instance);
  if (XR_FAILED(nextResult)) {
    dprint.Warning(
      "Next xrCreateApiLayerInstance failed: {}",
      xrresult_to_string(nextResult));
    return nextResult;
  }

  if (
    gKneeboard && gXRInstance
    && !SameXrHandle(*instance, gXRInstance)) {
    dprint("Secondary/probe XrInstance created while kneeboard is active; preserving primary instance");
    return XR_SUCCESS;
  }

  gHaveXR_EXT_hand_tracking_data_source = enabledDataSource;
  gHaveXR_KHR_vulkan_enable2 = false;

  for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
    const std::string_view extensionName {info->enabledExtensionNames[i]};
    dprint("Application enabled extension: {}", extensionName);
    if (extensionName == XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME) {
      dprint.Warning(
        "Application enabled XR_KHR_COMPOSITION_LAYER_DEPTH; runtime bugs are "
        "likely");
      continue;
    }
    if (extensionName == XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) {
      gHaveXR_KHR_vulkan_enable2 = true;
      continue;
    }
  }
  {
    std::scoped_lock lock(gHandSpaceMutex);
    DestroyManipActions();
    gPoseActions.clear();
    gManipActions.clear();
    gTrackedActionSpaces.clear();
    gAppHandSpaces = {};
    gAppAimSpaces = {};
    gControllerStates = {};
  }
  Next() = std::make_shared<OpenXRNext>(
    *instance, layerInfo->nextInfo->nextGetInstanceProcAddr);
  gXRInstance = *instance;
  gLeftHandPath = XR_NULL_PATH;
  gRightHandPath = XR_NULL_PATH;
  if (Next()->xrStringToPath) {
    Next()->xrStringToPath(*instance, "/user/hand/left", &gLeftHandPath);
    Next()->xrStringToPath(*instance, "/user/hand/right", &gRightHandPath);
  }

  dprint("Created API layer instance");

  return XR_SUCCESS;
}

/* PS >
 * [System.Diagnostics.Tracing.EventSource]::new("VDXROVR.OpenXR")
 * dad1beb7-473f-41bd-a502-8153994835fc
 */
TRACELOGGING_DEFINE_PROVIDER(
  gTraceProvider,
  "VDXROVR.OpenXR",
  (0xdad1beb7, 0x473f, 0x41bd, 0xa5, 0x02, 0x81, 0x53, 0x99, 0x48, 0x35, 0xfc));
}// namespace VDXROVR

using namespace VDXROVR;

BOOL WINAPI DllMain(HINSTANCE, const DWORD dwReason, LPVOID /*lpReserved*/) {
  switch (dwReason) {
    case DLL_PROCESS_ATTACH:
      TraceLoggingRegister(gTraceProvider);
      DPrintSettings::Set({
        .prefix = "VDXROVR-OpenXR",
      });
      dprint(
        "{} {}, {}",
        __FUNCTION__,
        Version::ReleaseName,
        IsElevated(GetCurrentProcess()) ? "elevated" : "not elevated");
      break;
    case DLL_PROCESS_DETACH:
      TraceLoggingUnregister(gTraceProvider);
      break;
  }
  return TRUE;
}

extern "C" XRAPI_ATTR XrResult XRAPI_CALL
VDXROVR_xrNegotiateLoaderApiLayerInterface(
  const XrNegotiateLoaderInfo*,
  const char* layerName,
  XrNegotiateApiLayerRequest* apiLayerRequest) {
  dprint("{}", __FUNCTION__);

  if (layerName != OpenXRApiLayerName) {
    dprint("Layer name mismatch:\n -{}\n +{}", OpenXRApiLayerName, layerName);
    return XR_ERROR_INITIALIZATION_FAILED;
  }

  // TODO: check version fields etc in loaderInfo

  apiLayerRequest->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
  apiLayerRequest->layerApiVersion = XR_CURRENT_API_VERSION;
  apiLayerRequest->getInstanceProcAddr = &VDXROVR::xrGetInstanceProcAddr;
  apiLayerRequest->createApiLayerInstance =
    &VDXROVR::xrCreateApiLayerInstance;
  return XR_SUCCESS;
}
