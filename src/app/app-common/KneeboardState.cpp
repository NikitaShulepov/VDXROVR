// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include <VDXROVR/APIEventServer.hpp>
#include <VDXROVR/CursorEvent.hpp>
#include <VDXROVR/DXResources.hpp>
#include <VDXROVR/DirectInputAdapter.hpp>
#include <VDXROVR/ITab.hpp>
#include <VDXROVR/InterprocessRenderer.hpp>
#include <VDXROVR/KneeboardState.hpp>
#include <VDXROVR/KneeboardView.hpp>
#include <VDXROVR/OpenXRMode.hpp>
#include <VDXROVR/PluginStore.hpp>
#include <VDXROVR/SHM/ActiveConsumers.hpp>
#include <VDXROVR/SteamVRKneeboard.hpp>
#include <VDXROVR/TabView.hpp>
#include <VDXROVR/TabletInputAdapter.hpp>
#include <VDXROVR/TabsList.hpp>
#include <VDXROVR/TroubleshootingStore.hpp>
#include <VDXROVR/UserAction.hpp>
#include <VDXROVR/Win32.hpp>

#include <VDXROVR/config.hpp>
#include <VDXROVR/BrowserTab.hpp>
#include <VDXROVR/WindowCaptureTab.hpp>

#include <VDXROVR/dprint.hpp>
#include <VDXROVR/final_release_deleter.hpp>
#include <VDXROVR/scope_exit.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <numbers>
#include <regex>
#include <string>
#include <unordered_set>

namespace VDXROVR {

task<audited_ptr<KneeboardState>> KneeboardState::Create(
  HWND hwnd,
  audited_ptr<DXResources> dxr) {
  audited_ptr<KneeboardState> ret {new KneeboardState(hwnd, dxr)};
  co_await ret->Init();
  co_return std::move(ret);
}

task<void> KneeboardState::ReleaseHwndResources() {
  mDirectInput = {};
  co_await this->StopTabletInput();
  co_return;
}

std::shared_ptr<PluginStore> KneeboardState::GetPluginStore() const {
  return mPluginStore;
}

KneeboardState::KneeboardState(HWND hwnd, const audited_ptr<DXResources>& dxr)
  : mHwnd(hwnd),
    mDXResources(dxr) {
  mQueueFlushedEvent = Win32::or_throw::CreateEventW(
    nullptr,
    /* bManualReset = */ TRUE,
    /* bInitialState = */ FALSE,
    nullptr);
}

task<void> KneeboardState::Init() {
  VDXROVR_TraceLoggingCoro("KneeboardState::Init()");

  const scope_success saveMigratedSettings([this]() { this->SaveSettings(); });

  AddEventListener(
    this->evFrameTimerPreEvent,
    std::bind_front(&KneeboardState::BeforeFrame, this));
  AddEventListener(
    this->evFrameTimerPostEvent,
    std::bind_front(&KneeboardState::AfterFrame, this));

  mPluginStore = std::make_shared<PluginStore>();
  mTabsList = co_await TabsList::Create(mDXResources, this, mSettings.mTabs);
  AddEventListener(
    mTabsList->evSettingsChangedEvent,
    std::bind_front(&KneeboardState::SaveSettings, this));
  AddEventListener(mTabsList->evTabsChangedEvent, [this]() {
    const auto tabs = mTabsList->GetTabs();

    for (auto& view: mViews) {
      view->SetTabs(tabs);
    }
    if (mAppWindowView) {
      mAppWindowView->SetTabs(tabs);
    }
  });

  mDirectInput = DirectInputAdapter::Create(mHwnd, mSettings.mDirectInput);
  AddEventListener(mDirectInput->evUserActionEvent, [this](auto action) {
    this->EnqueueOrderedEvent(
      std::bind_front(&KneeboardState::PostUserAction, this, action));
  });
  AddEventListener(
    mDirectInput->evSettingsChangedEvent,
    std::bind_front(&KneeboardState::SaveSettings, this));
  AddEventListener(
    mDirectInput->evAttachedControllersChangedEvent,
    this->evInputDevicesChangedEvent);

  AddEventListener(
    this->evSettingsChangedEvent,
    std::bind_front(&KneeboardState::SetRepaintNeeded, this));

  InitializeViews();
  AcquireExclusiveResources();
}

KneeboardState::~KneeboardState() noexcept {
  VDXROVR_TraceLoggingScope("KneeboardState::~KneeboardState()");
  dprint("~KneeboardState()");
}

std::vector<std::shared_ptr<KneeboardView>>
KneeboardState::GetAllViewsInFixedOrder() const {
  return {mViews.begin(), mViews.end()};
}

std::vector<ViewRenderInfo> KneeboardState::GetViewRenderInfo() const {
  VDXROVR_TraceLoggingScopedActivity(
    activity, "KneeboardState::GetViewRenderInfo()");
  std::vector<ViewRenderInfo> ret;

  const auto count =
    std::min<std::size_t>(mSettings.mViews.mViews.size(), MaxViewCount);
  if (count > mViews.size()) [[unlikely]] {
    fatal("View count mismatch");
  }
  for (size_t i = 0; i < count; ++i) {
    const auto& viewConfig = mSettings.mViews.mViews.at(i);
    if (!viewConfig.mVR.mEnabled) {
      continue;
    }
    const auto view = mViews.at(i);
    const auto contentSize = view->GetPreferredSize();

    const auto layout = view->GetIPCRenderLayout();
    const auto layoutSize =
      (layout.mSize == PixelSize {}) ? ErrorPixelSize : layout.mSize;
    const auto contentLocation = (layout.mSize == PixelSize {})
      ? PixelRect {{0, 0}, ErrorPixelSize}
      : layout.mContent;
    const PixelRect fullLocation {
      {0, 0},
      layoutSize,
    };

    ret.push_back(
      ViewRenderInfo {
        .mView = view,
        .mVR = viewConfig.mVR.Resolve(
          contentSize, fullLocation, contentLocation, mSettings.mViews.mViews),
        .mFullSize = layoutSize,
        .mIsActiveForInput = (i == mInputViewIndex),
      });

    TraceLoggingWriteTagged(
      activity,
      "KneeboardState::GetViewRenderInfo()/View",
      TraceLoggingHexUInt64(
        view->GetRuntimeID().GetTemporaryValue(), "RuntimeID"),
      TraceLoggingGuid(view->GetPersistentGUID(), "PersistentID"),
      VDXROVR_TraceLoggingSize2D(
        contentSize.mPixelSize, "PreferredPixelSize"),
      VDXROVR_TraceLoggingRect(
        (ret.back().mVR ? ret.back().mVR->mLocationOnTexture : PixelRect {}),
        "VRLocationOnTexture"));
  }

  return ret;
}

std::shared_ptr<KneeboardView> KneeboardState::GetActiveViewForGlobalInput()
  const {
  if (mAppWindowIsForeground) {
    return GetAppWindowView();
  }
  return GetActiveInGameView();
}

std::shared_ptr<KneeboardView> KneeboardState::GetActiveInGameView() const {
  // Never a view that is hidden in VR, so none if every view is hidden
  const auto view = GetMostRecentlyActiveInGameView();
  if (view && !IsVisibleInVR(*view)) {
    return nullptr;
  }
  return view;
}

std::shared_ptr<KneeboardView> KneeboardState::GetMostRecentlyActiveInGameView()
  const {
  if (mInputViewIndex >= mViews.size()) {
    if (mViews.empty()) {
      dprint.Error(
        "No views in KneeboardState::GetMostRecentlyActiveInGameView()");
      return nullptr;
    }
    return mViews.front();
  }
  return mViews.at(mInputViewIndex);
}

bool KneeboardState::IsVisibleInVR(const KneeboardView& view) const {
  const auto& views = mSettings.mViews.mViews;
  const auto it =
    std::ranges::find(views, view.GetPersistentGUID(), &ViewSettings::mGuid);
  return it != views.end() && it->mVR.mEnabled;
}

bool KneeboardState::EnsureActiveInGameViewIsVisible() {
  const auto count = mViews.size();
  if (count == 0 || mInputViewIndex >= count) {
    return false;
  }
  if (IsVisibleInVR(*mViews.at(mInputViewIndex))) {
    return false;
  }
  for (size_t offset = 1; offset < count; ++offset) {
    const auto i = (mInputViewIndex + offset) % count;
    if (!IsVisibleInVR(*mViews.at(i))) {
      continue;
    }
    mViews.at(mInputViewIndex)->PostCursorEvent({});
    dprint(
      "Active view is hidden in VR, giving input focus to view {} at index {}",
      mViews.at(i)->GetPersistentGUID(),
      i);
    mInputViewIndex = felly::numeric_cast<uint8_t>(i);
    return true;
  }
  // Every view is hidden; keep `mInputViewIndex` for the app window
  mViews.at(mInputViewIndex)->PostCursorEvent({});
  return true;
}

void KneeboardState::SetActiveInGameView(KneeboardViewID runtimeID) {
  VDXROVR_TraceLoggingScope(
    "KneeboardState::SetActiveInGameView()",
    TraceLoggingValue(runtimeID.GetTemporaryValue(), "RuntimeID"));
  for (int i = 0; i < mViews.size(); ++i) {
    if (mViews.at(i)->GetRuntimeID() != runtimeID) {
      continue;
    }
    if (mInputViewIndex == i) {
      return;
    }
    // Not logged: `AfterFrame()` retries every frame while VR reports it
    if (!IsVisibleInVR(*mViews.at(i))) {
      return;
    }
    mViews.at(mInputViewIndex)->PostCursorEvent({});
    TraceLoggingWrite(
      gTraceProvider,
      "KneeboardState::SetActiveInGameView()/SettingView",
      TraceLoggingGuid(mViews.at(i)->GetPersistentGUID(), "GUID"));
    dprint(
      "Giving input focus to view {} at index {}",
      mViews.at(i)->GetPersistentGUID(),
      i);
    mInputViewIndex = felly::numeric_cast<uint8_t>(i);
    this->SetRepaintNeeded();
    evActiveViewChangedEvent.Emit();
    return;
  }
  dprint(
    "Asked to give input focus to view {:#016x}, but couldn't find it",
    runtimeID.GetTemporaryValue());
}

std::shared_ptr<KneeboardView> KneeboardState::GetAppWindowView() const {
  if (mSettings.mViews.mAppWindowMode == AppWindowViewMode::Independent) {
    return mAppWindowView;
  }
  // Hiding a view only hides it in VR, so the app window keeps showing it
  return GetMostRecentlyActiveInGameView();
}

void KneeboardState::NotifyAppWindowIsForeground(bool isForeground) {
  VDXROVR_TraceLoggingScope(
    "KneeboardState::NotifyAppWindowIsForeground()",
    TraceLoggingValue(isForeground, "isForeground"));
  mAppWindowIsForeground = isForeground;
}

task<void> KneeboardState::DisposeAsync() noexcept {
  const auto disposing = co_await mDisposal.StartOnce();
  if (!disposing) {
    co_return;
  }

  const auto keepAlive = shared_from_this();

  auto children = mTabsList->GetTabs() | std::views::transform([](auto it) {
                    return std::dynamic_pointer_cast<IHasDisposeAsync>(it);
                  })
    | std::views::filter([](auto it) { return static_cast<bool>(it); })
    | std::views::transform([](auto it) { return it->DisposeAsync(); })
    | std::ranges::to<std::vector>();
  for (auto& child: children) {
    co_await std::move(child);
  }

  // We don't particularly care about things that are still in the queue, but if
  // something has been started, we need to wait for it to finish
  if (mFlushingQueue) {
    co_await winrt::resume_on_signal(mQueueFlushedEvent.get());
  }

  RemoveAllEventListeners();
  co_await ReleaseExclusiveResources();
}

task<void> KneeboardState::PostUserAction(UserAction action) {
  if (winrt::apartment_context() != mUIThread) {
    dprint("User action in wrong thread!");
    VDXROVR_BREAK;
    co_return;
  }
  VDXROVR_TraceLoggingCoro(
    "KneeboardState::PostUserAction()",
    TraceLoggingValue(to_string(action).c_str(), "Action"));

  evUserActionEvent.Emit(action);

  switch (action) {
    case UserAction::TOGGLE_VISIBILITY:
    case UserAction::SHOW:
      // If every view was hidden individually, this would still show nothing
      if (co_await this->ShowAllViewsIfAllHidden()) {
        mInterprocessRenderer->PostUserAction(UserAction::SHOW);
        co_return;
      }
      mInterprocessRenderer->PostUserAction(action);
      co_return;
    case UserAction::HIDE:
      mInterprocessRenderer->PostUserAction(action);
      co_return;
    case UserAction::TOGGLE_FORCE_ZOOM: {
      auto& forceZoom = this->mSettings.mVR.mForceZoom;
      forceZoom = !forceZoom;
      this->SaveSettings();
      this->SetRepaintNeeded();
      co_return;
    }
    case UserAction::RECENTER_VR:
      dprint("Recentering");
      this->mSettings.mVR.mRecenterCount++;
      this->SetRepaintNeeded();
      co_return;
    case UserAction::SWAP_FIRST_TWO_VIEWS:
      if (mViews.size() >= 2) {
        mViews.at(0)->SwapState(*mViews.at(1));
      } else {
        dprint(
          "Switching the first two views requires 2 views, but there are {} "
          "views",
          mViews.size());
      }
      co_return;
    case UserAction::PREVIOUS_TAB:
    case UserAction::NEXT_TAB:
    case UserAction::PREVIOUS_PAGE:
    case UserAction::NEXT_PAGE:
    case UserAction::PREVIOUS_BOOKMARK:
    case UserAction::NEXT_BOOKMARK:
    case UserAction::TOGGLE_BOOKMARK:
      if (const auto view = GetActiveViewForGlobalInput()) {
        co_await view->PostUserAction(action);
      }
      co_return;
    case UserAction::PREVIOUS_PROFILE:
      co_await this->SwitchProfile(Direction::Previous);
      co_return;
    case UserAction::NEXT_PROFILE:
      co_await this->SwitchProfile(Direction::Next);
      co_return;
    case UserAction::ENABLE_TINT:
      this->mSettings.mUI.mTint.mEnabled = true;
      this->SaveSettings();
      co_return;
    case UserAction::DISABLE_TINT:
      this->mSettings.mUI.mTint.mEnabled = false;
      this->SaveSettings();
      co_return;
    case UserAction::TOGGLE_TINT:
      this->mSettings.mUI.mTint.mEnabled = !this->mSettings.mUI.mTint.mEnabled;
      this->SaveSettings();
      co_return;
    case UserAction::CYCLE_ACTIVE_VIEW:
      if (this->mViews.size() < 2) {
        co_return;
      }
      // Skip hidden views; the active view must be visible
      for (size_t offset = 1; offset < mViews.size(); ++offset) {
        const auto i = (mInputViewIndex + offset) % mViews.size();
        if (IsVisibleInVR(*mViews.at(i))) {
          this->SetActiveInGameView(mViews.at(i)->GetRuntimeID());
          break;
        }
      }
      co_return;
    case UserAction::INCREASE_BRIGHTNESS: {
      auto& tint = this->mSettings.mUI.mTint;
      tint.mEnabled = true;
      tint.mBrightness =
        std::clamp(tint.mBrightness + tint.mBrightnessStep, 0.0f, 1.0f);
      this->SaveSettings();
      co_return;
    }
    case UserAction::DECREASE_BRIGHTNESS: {
      auto& tint = this->mSettings.mUI.mTint;
      tint.mEnabled = true;
      tint.mBrightness =
        std::clamp(tint.mBrightness - tint.mBrightnessStep, 0.0f, 1.0f);
      this->SaveSettings();
      co_return;
    }
    case UserAction::REPAINT_NOW:
      this->SetRepaintNeeded();
      co_return;
  }
  // Use `return` instead of `break` above
  VDXROVR_BREAK;
}

void KneeboardState::OnGameChangedEvent(
  DWORD processID,
  const std::filesystem::path& game) {
  SHM::ActiveConsumers::Clear();
  if (processID) {
    mCurrentGame = {
      processID,
      game,
      std::chrono::steady_clock::now(),
    };
    mMostRecentGame = mCurrentGame;
  } else {
    mCurrentGame = {};
  }
  this->evGameChangedEvent.Emit(processID, game);
}

void KneeboardState::OnAPIEvent(APIEvent ev) noexcept {
  if (winrt::apartment_context() != mUIThread) {
    dprint("API event in wrong thread!");
    VDXROVR_BREAK;
  }
  TroubleshootingStore::Get()->OnAPIEvent(ev);

  mOrderedEventQueue.push(
    std::bind_front(&KneeboardState::ProcessAPIEvent, this, ev));
}

void KneeboardState::EnqueueOrderedEvent(std::function<task<void>()> event) {
  mOrderedEventQueue.push(event);
}

task<void> KneeboardState::FlushOrderedEventQueue(
  std::chrono::time_point<std::chrono::steady_clock> stopAt) {
  if (mFlushingQueue) {
    VDXROVR_TraceLoggingWrite(
      "KneeboardState::FlushOrderedEventQueue()/AlreadyFlushing");
    co_await winrt::resume_on_signal(mQueueFlushedEvent.get());
    co_return;
  }
  if (mOrderedEventQueue.empty()) {
    VDXROVR_TraceLoggingWrite(
      "KneeboardState::FlushOrderedEventQueue()/Empty");
    co_return;
  }
  VDXROVR_TraceLoggingCoro(
    "KneeboardState::FlushOrderedEventQueue()/Flush");

  mFlushingQueue = true;

  ResetEvent(mQueueFlushedEvent.get());
  scope_exit signalCompletion([this]() {
    SetEvent(mQueueFlushedEvent.get());
    mFlushingQueue = false;
  });

  size_t processed = 0;
  while (std::chrono::steady_clock::now() < stopAt
         && !mOrderedEventQueue.empty()) {
    auto it = std::move(mOrderedEventQueue.front());
    mOrderedEventQueue.pop();
    co_await it();
    ++processed;
  }

  VDXROVR_TraceLoggingWrite(
    "KneeboardState::FlushOrderedEventQueue()/Stats",
    TraceLoggingValue(processed, "Processed"),
    TraceLoggingValue(mOrderedEventQueue.size(), "Remaining"));
}

task<void> KneeboardState::ProcessAPIEvent(APIEvent ev) noexcept {
  const auto tabs = mTabsList->GetTabs();

  if (ev.name == APIEvent::EVT_REMOTE_USER_ACTION) {
#define IT(ACTION) \
  if (ev.value == #ACTION) { \
    co_await PostUserAction(UserAction::ACTION); \
    co_return; \
  }
    VDXROVR_USER_ACTIONS
#undef IT
  }

  if (ev.name == APIEvent::EVT_PLUGIN_TAB_CUSTOM_ACTION) {
    const auto parsed = ev.ParsedValue<PluginTabCustomActionEvent>();
    const auto receiver = this->GetActiveViewForGlobalInput();
    if (receiver) {
      receiver->PostCustomAction(parsed.mActionID, parsed.mExtraData);
    }
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_TAB_BY_ID) {
    const auto parsed = ev.ParsedValue<SetTabByIDEvent>();
    winrt::guid guid;
    try {
      guid = winrt::guid {parsed.mID};
    } catch (const std::invalid_argument&) {
      dprint("Failed to set tab by ID: '{}' is not a valid GUID", parsed.mID);
      co_return;
    }
    const auto tab = std::ranges::find_if(
      tabs, [guid](const auto& tab) { return tab->GetPersistentID() == guid; });
    if (tab == tabs.end()) {
      dprint(
        "Asked to switch to tab with ID '{}', but can't find it", parsed.mID);
      co_return;
    }
    this->SetCurrentTab(*tab, parsed);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_TAB_BY_NAME) {
    const auto parsed = ev.ParsedValue<SetTabByNameEvent>();
    const auto tab = std::ranges::find_if(tabs, [parsed](const auto& tab) {
      return parsed.mName == tab->GetTitle();
    });
    if (tab == tabs.end()) {
      dprint(
        "Asked to switch to tab with name '{}', but can't find it",
        parsed.mName);
      co_return;
    }
    this->SetCurrentTab(*tab, parsed);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_TAB_BY_INDEX) {
    const auto parsed = ev.ParsedValue<SetTabByIndexEvent>();
    if (parsed.mIndex >= tabs.size()) {
      dprint(
        "Asked to switch to tab index {}, but there aren't that many tabs",
        parsed.mIndex);
      co_return;
    }
    this->SetCurrentTab(tabs.at(parsed.mIndex), parsed);
    co_return;
  }

  using Profile = ProfileSettings::Profile;
  if (ev.name == APIEvent::EVT_SET_PROFILE_BY_GUID) {
    const auto parsed = ev.ParsedValue<SetProfileByGUIDEvent>();
    if (!mProfiles.mEnabled) {
      dprint("Asked to switch profiles, but profiles are disabled");
    }
    const winrt::guid guid {parsed.mGUID};
    auto it = std::ranges::find(mProfiles.mProfiles, guid, &Profile::mGuid);
    if (it == mProfiles.mProfiles.end()) {
      dprint(
        "Asked to switch to profile with GUID {}, but it doesn't exist", guid);
      co_return;
    }
    ProfileSettings newSettings(mProfiles);
    newSettings.mActiveProfile = guid;
    co_await this->SetProfileSettings(newSettings);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_PROFILE_BY_NAME) {
    const auto parsed = ev.ParsedValue<SetProfileByNameEvent>();
    if (!mProfiles.mEnabled) {
      dprint("Asked to switch profiles, but profiles are disabled");
    }
    auto it =
      std::ranges::find(mProfiles.mProfiles, parsed.mName, &Profile::mName);
    if (it == mProfiles.mProfiles.end()) {
      dprint(
        "Asked to switch to profile with ID '{}', but it doesn't exist",
        parsed.mName);
      co_return;
    }
    ProfileSettings newSettings(mProfiles);
    newSettings.mActiveProfile = it->mGuid;
    co_await this->SetProfileSettings(newSettings);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_BRIGHTNESS) {
    const auto parsed = ev.TryParsedValue<SetBrightnessEvent>();
    if (!parsed) {
      dprint("Ignoring malformed SetBrightness event: {}", parsed.error().what);
      co_return;
    }
    auto& tint = this->mSettings.mUI.mTint;
    tint.mEnabled = true;
    switch (parsed->mMode) {
      case SetBrightnessEvent::Mode::Absolute:
        if (parsed->mBrightness < 0 || parsed->mBrightness > 1) {
          dprint(
            "Requested absolute brightness '{}' is outside of range 0 to 1",
            parsed->mBrightness);
          co_return;
        }
        tint.mBrightness = parsed->mBrightness;
        break;
      case SetBrightnessEvent::Mode::Relative:
        if (parsed->mBrightness < -1 || parsed->mBrightness > 1) {
          dprint(
            "Requested relative brightness '{}' is outside of range -1 to 1",
            parsed->mBrightness);
          co_return;
        }
        tint.mBrightness =
          std::clamp(tint.mBrightness + parsed->mBrightness, 0.0f, 1.0f);
        break;
    }
    this->SaveSettings();
    co_return;
  }

  if (ev.name == APIEvent::EVT_NUDGE_VR_VIEW) {
    const auto parsed = ev.TryParsedValue<NudgeVRViewEvent>();
    if (!parsed) {
      dprint("Ignoring malformed NudgeVRView event: {}", parsed.error().what);
      co_return;
    }
    co_await this->NudgeVRView(*parsed);
    co_return;
  }
  if (ev.name == APIEvent::EVT_SET_VR_MANIPULATED_TRANSFORM) {
    const auto parsed = ev.TryParsedValue<SetVRManipulatedTransformEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed SetVRManipulatedTransform event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->SetVRManipulatedTransform(*parsed);
    co_return;
  }
  if (ev.name == APIEvent::EVT_VR_CONTENT_POINTER) {
    const auto parsed = ev.TryParsedValue<VRContentPointerEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed VRContentPointer event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->VRContentPointer(*parsed);
    co_return;
  }
  if (ev.name == APIEvent::EVT_VR_WINDOW_INPUT) {
    const auto parsed = ev.TryParsedValue<VRWindowInputEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed VRWindowInput event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->HandleVRWindowInput(*parsed);
    co_return;
  }
  if (ev.name == APIEvent::EVT_VR_OVERLAY_MANAGE) {
    const auto parsed = ev.TryParsedValue<VROverlayManageEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed VROverlayManage event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->ManageVROverlay(*parsed);
    co_return;
  }
  if (ev.name == APIEvent::EVT_VR_TAB_MENU) {
    const auto parsed = ev.TryParsedValue<VRTabMenuEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed VRTabMenu event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->HandleVRTabMenuEvent(*parsed);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SHOW_VR_VIEW) {
    const auto parsed = ev.TryParsedValue<ShowVRViewEvent>();
    if (!parsed) {
      dprint("Ignoring malformed ShowVRView event: {}", parsed.error().what);
      co_return;
    }
    co_await this->ChangeVRViewVisibility(parsed->mKneeboard, UserAction::SHOW);
    co_return;
  }

  if (ev.name == APIEvent::EVT_HIDE_VR_VIEW) {
    const auto parsed = ev.TryParsedValue<HideVRViewEvent>();
    if (!parsed) {
      dprint("Ignoring malformed HideVRView event: {}", parsed.error().what);
      co_return;
    }
    co_await this->ChangeVRViewVisibility(parsed->mKneeboard, UserAction::HIDE);
    co_return;
  }

  if (ev.name == APIEvent::EVT_TOGGLE_VR_VIEW_VISIBILITY) {
    const auto parsed = ev.TryParsedValue<ToggleVRViewVisibilityEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed ToggleVRViewVisibility event: {}",
        parsed.error().what);
      co_return;
    }
    co_await this->ChangeVRViewVisibility(
      parsed->mKneeboard, UserAction::TOGGLE_VISIBILITY);
    co_return;
  }

  if (ev.name == APIEvent::EVT_SET_VR_VIEW_OPACITY) {
    const auto parsed = ev.TryParsedValue<SetVRViewOpacityEvent>();
    if (!parsed) {
      dprint(
        "Ignoring malformed SetVRViewOpacity event: {}", parsed.error().what);
      co_return;
    }
    co_await this->SetVRViewOpacity(*parsed);
    co_return;
  }

  this->evAPIEvent.Emit(ev);
}

void KneeboardState::SetCurrentTab(
  const std::shared_ptr<ITab>& tab,
  const BaseSetTabEvent& extra) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);

  std::shared_ptr<KneeboardView> view;
  if (extra.mKneeboard == 0) {
    view = GetActiveViewForGlobalInput();
  } else if (extra.mKneeboard <= mViews.size()) {
    view = mViews.at(extra.mKneeboard - 1);
  } else {
    dprint(
      "Requested kneeboard index {} does not exist, using active "
      "kneeboard",
      extra.mKneeboard);
    view = GetActiveViewForGlobalInput();
  }
  if (!view) {
    dprint("No active kneeboard, so can not set tab");
    return;
  }
  view->SetCurrentTabByRuntimeID(tab->GetRuntimeID());
  const auto pageIDs = tab->GetPageIDs();
  const auto pageCount = pageIDs.size();
  if (extra.mPageNumber != 0 && pageCount > 1) {
    const auto pageIndex = extra.mPageNumber - 1;
    if (pageIndex < pageCount) {
      view->GetCurrentTabView()->SetPageID(pageIDs.at(pageIndex));
    } else {
      dprint("Requested page index {} >= count {}", pageIndex, pageCount);
    }
  }
}

std::vector<std::shared_ptr<UserInputDevice>> KneeboardState::GetInputDevices()
  const {
  std::vector<std::shared_ptr<UserInputDevice>> devices;
  for (const auto& subDevices:
       {mTabletInput->GetDevices(), mDirectInput->GetDevices()}) {
    devices.reserve(devices.size() + subDevices.size());
    for (const auto& device: subDevices) {
      devices.push_back(device);
    }
  }
  return devices;
}

task<void> KneeboardState::SetViewsSettings(const ViewsSettings& view) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);

  mSettings.mViews = view;
  this->InitializeViews();

  this->SaveSettings();
  this->SetRepaintNeeded();
  co_return;
}

task<void> KneeboardState::SetUISettings(const UISettings& value) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);
  mSettings.mUI = value;
  this->SaveSettings();

  this->SetRepaintNeeded();

  co_return;
}

task<void> KneeboardState::SetVRSettings(const VRSettings& value) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);

  if (value.mEnableSteamVR != mSettings.mVR.mEnableSteamVR) {
    if (!value.mEnableSteamVR) {
      mOpenVRThread = {};
    } else {
      this->StartOpenVRThread();
    }
  }

  if (value.mEnableGazeInputFocus != mSettings.mVR.mEnableGazeInputFocus) {
    mViews.at(mInputViewIndex)->PostCursorEvent({});
    mInputViewIndex = 0;
    std::ignore = this->EnsureActiveInGameViewIsVisible();
    this->evActiveViewChangedEvent.Emit();
  }

  mSettings.mVR = value;
  this->SaveSettings();
  this->SetRepaintNeeded();

  co_return;
}

task<void> KneeboardState::SetAppSettings(const AppSettings& value) {
  const EventDelay delay;// lock must be released first
  {
    const std::unique_lock lock(*this);
    mSettings.mApp = value;
    this->SaveSettings();
  }
  co_return;
}

TabsList* KneeboardState::GetTabsList() const { return mTabsList.get(); }

InterprocessRenderer* KneeboardState::GetInterprocessRenderer() const {
  return mInterprocessRenderer.get();
}

std::shared_ptr<TabletInputAdapter> KneeboardState::GetTabletInputAdapter()
  const {
  return mTabletInput;
}

std::optional<GameProcess> KneeboardState::GetCurrentGame() const {
  return mCurrentGame;
}

std::optional<GameProcess> KneeboardState::GetMostRecentGame() const {
  return mMostRecentGame;
}

ProfileSettings KneeboardState::GetProfileSettings() const { return mProfiles; }

task<void> KneeboardState::SetProfileSettings(
  ProfileSettings profiles,
  std::source_location caller) {
  if (profiles.mActiveProfile != mProfiles.mActiveProfile) {
    dprint(
      "Switching to profile: '{}' - caller: {}",
      profiles.mActiveProfile,
      caller);
  }
  // We want the evSettingsChanged event in particular to be emitted
  // first, so that we don't save
  mSaveSettingsEnabled = false;
  const scope_exit storeFutureChanges(
    [this]() { mSaveSettingsEnabled = true; });

  const EventDelay delay;// lock must be released first
  std::unique_lock lock(*this);

  this->evCurrentProfileChangedEvent.Emit();
  this->evProfileSettingsChangedEvent.Emit();

  const auto oldID = mProfiles.mActiveProfile;
  mProfiles = profiles;
  if (!mProfiles.mEnabled) {
    mProfiles.mActiveProfile = profiles.mDefaultProfile;
  }
  mProfiles.Save();

  const auto newID = mProfiles.mActiveProfile;
  if (oldID == newID) {
    co_return;
  }

  const auto newSettings =
    Settings::Load(mProfiles.mDefaultProfile, mProfiles.mActiveProfile);
  mSettings = newSettings;

  // Avoid partially overwriting the new profile with
  // the old profile

  co_await mTabsList->LoadSettings(newSettings.mTabs);
  co_await this->SetViewsSettings(newSettings.mViews);

  co_await this->SetAppSettings(newSettings.mApp);
  co_await this->SetDoodlesSettings(newSettings.mDoodles);
  mDirectInput->LoadSettings(newSettings.mDirectInput);
  mTabletInput->LoadSettings(newSettings.mTabletInput);
  co_await this->SetVRSettings(newSettings.mVR);

  this->evSettingsChangedEvent.Emit();
  this->SetRepaintNeeded();
}

void KneeboardState::SaveSettings() {
  if (!mSaveSettingsEnabled) {
    return;
  }

  if (mTabsList) {
    mSettings.mTabs = mTabsList->GetSettings();
  }
  if (mTabletInput) {
    mSettings.mTabletInput = mTabletInput->GetSettings();
  }
  if (mDirectInput) {
    mSettings.mDirectInput = mDirectInput->GetSettings();
  }

  mSettings.Save(mProfiles.mDefaultProfile, mProfiles.mActiveProfile);
  evSettingsChangedEvent.Emit();
}

task<void> KneeboardState::SetDoodlesSettings(const DoodleSettings& value) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);
  mSettings.mDoodles = value;
  this->SaveSettings();
  co_return;
}

task<void> KneeboardState::SetTextSettings(const TextSettings& value) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);
  mSettings.mText = value;
  this->SaveSettings();
  co_return;
}

void KneeboardState::StartOpenVRThread() {
  mOpenVRThread = {
    "VDXROVR OpenVR Client",
    [](std::stop_token stopToken) -> task<void> {
      TraceLoggingWrite(gTraceProvider, "OpenVRThread/Start");
      {
        try {
          SteamVRKneeboard steamVR;
          co_await steamVR.Run(stopToken);
        } catch (const D3D11Resources::UnusableError& e) {
          MessageBoxA(
            nullptr,
            std::format(
              "Failed to start OpenVR overlay:\n\n{}\n\nSee "
              "https://github.com/NikitaShulepov/VDXROVR",
              e.what())
              .c_str(),
            "Direct3D11 is unusable",
            MB_OK | MB_ICONERROR);
        }
      }
      TraceLoggingWrite(gTraceProvider, "OpenVRThread/Stop");
    },
  };
}

void KneeboardState::StartTabletInput() {
  mTabletInput = TabletInputAdapter::Create(this, mSettings.mTabletInput);
  AddEventListener(
    mTabletInput->evDeviceConnectedEvent, this->evInputDevicesChangedEvent);
  AddEventListener(mTabletInput->evUserActionEvent, [this](auto action) {
    this->EnqueueOrderedEvent(
      std::bind_front(&KneeboardState::PostUserAction, this, action));
  });
  AddEventListener(
    mTabletInput->evSettingsChangedEvent,
    std::bind_front(&KneeboardState::SaveSettings, this));
}

task<void> KneeboardState::SetDirectInputSettings(
  const DirectInputSettings& settings) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);

  mDirectInput->LoadSettings(settings);
  co_return;
}

task<void> KneeboardState::SetTabletInputSettings(
  const TabletSettings& settings) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);
  mTabletInput->LoadSettings(settings);
  co_return;
}

task<void> KneeboardState::SetTabsSettings(const nlohmann::json& j) {
  const EventDelay delay;// lock must be released first
  const std::unique_lock lock(*this);
  co_await mTabsList->LoadSettings(j);
}

task<void> KneeboardState::ReleaseExclusiveResources() {
  VDXROVR_TraceLoggingCoro("ReleaseExclusiveResources");
  mOpenVRThread = {};
  mInterprocessRenderer = {};
  mAPIEventServer = {};

  co_await this->StopTabletInput();
  co_return;
}

task<void> KneeboardState::StopTabletInput() {
  VDXROVR_TraceLoggingCoro("KneeboardState::StopTabletInput()");
  if (mTabletInput) {
    co_await mTabletInput->DisposeAsync();
    mTabletInput = {};
  }
}

void KneeboardState::AcquireExclusiveResources() {
  mInterprocessRenderer = InterprocessRenderer::Create(mDXResources, this);
  if (mSettings.mVR.mEnableSteamVR) {
    StartOpenVRThread();
  }

  StartTabletInput();

  mAPIEventServer = APIEventServer::Create();
  AddEventListener(
    mAPIEventServer->evAPIEvent,
    std::bind_front(&KneeboardState::OnAPIEvent, this));
}

task<void> KneeboardState::NudgeVRView(const NudgeVRViewEvent& event) {
  std::shared_ptr<KneeboardView> kneeboard;
  if (event.mKneeboard == 0) {
    kneeboard = GetActiveInGameView();
  } else if (event.mKneeboard <= mViews.size()) {
    kneeboard = mViews.at(event.mKneeboard - 1);
  }
  if (!kneeboard) {
    dprint("NudgeVRView: kneeboard {} does not exist", event.mKneeboard);
    co_return;
  }

  auto viewsSettings = mSettings.mViews;
  auto view = std::ranges::find(
    viewsSettings.mViews, kneeboard->GetPersistentGUID(), &ViewSettings::mGuid);
  if (
    view == viewsSettings.mViews.end()
    || view->mVR.GetType() != ViewVRSettings::Type::Independent) {
    dprint(
      "NudgeVRView: kneeboard {} does not have its own VR settings",
      event.mKneeboard);
    co_return;
  }

  for (const auto& delta:
       {event.mX,
        event.mEyeY,
        event.mZ,
        event.mRX,
        event.mRY,
        event.mRZ,
        event.mMaxWidth,
        event.mMaxHeight}) {
    if (delta && !std::isfinite(*delta)) {
      dprint("NudgeVRView: ignoring event with a non-finite value");
      co_return;
    }
  }

  auto config = view->mVR.GetIndependentSettings();
  auto& pose = config.mPose;
  auto& size = config.mMaximumPhysicalSize;
  const auto nudge = [](float& value, const std::optional<float>& delta) {
    if (delta) {
      value += *delta;
    }
  };
  // Keep rotations within +/- pi, the range the settings app shows
  const auto nudgeAngle = [](float& value, const std::optional<float>& delta) {
    if (delta) {
      value = std::remainder(value + *delta, 2 * std::numbers::pi_v<float>);
    }
  };
  nudge(pose.mX, event.mX);
  nudge(pose.mEyeY, event.mEyeY);
  nudge(pose.mZ, event.mZ);
  nudgeAngle(pose.mRX, event.mRX);
  nudgeAngle(pose.mRY, event.mRY);
  nudgeAngle(pose.mRZ, event.mRZ);
  nudge(size.mWidth, event.mMaxWidth);
  nudge(size.mHeight, event.mMaxHeight);
  // A nudge can't make the kneeboard vanish or flip
  size.mWidth = std::max(size.mWidth, 0.01f);
  size.mHeight = std::max(size.mHeight, 0.01f);

  view->mVR.SetIndependentSettings(config);
  co_await this->SetViewsSettings(viewsSettings);
}

task<void> KneeboardState::SetVRManipulatedTransform(
  const SetVRManipulatedTransformEvent& event) {
  for (const auto& opt:
       {event.mX,
        event.mEyeY,
        event.mZ,
        event.mRX,
        event.mRY,
        event.mRZ,
        event.mHeadOffsetX,
        event.mHeadOffsetY,
        event.mHeadOffsetZ,
        event.mHeadPitchDeg,
        event.mHeadYawDeg,
        event.mHandOffsetX,
        event.mHandOffsetY,
        event.mHandOffsetZ,
        event.mHandPitchDeg,
        event.mHandForwardX,
        event.mHandForwardY,
        event.mHandForwardZ,
        event.mMaxWidth,
        event.mMaxHeight}) {
    if (opt && !std::isfinite(*opt)) {
      dprint("SetVRManipulatedTransform: ignoring non-finite value");
      co_return;
    }
  }

  std::shared_ptr<KneeboardView> kneeboard;
  if (event.mLayerID != 0) {
    for (const auto& v : mViews) {
      if (v && v->GetRuntimeID().GetTemporaryValue() == event.mLayerID) {
        kneeboard = v;
        break;
      }
    }
  }
  if (!kneeboard) {
    if (event.mKneeboard == 0) {
      kneeboard = GetActiveInGameView();
    } else if (event.mKneeboard <= mViews.size()) {
      kneeboard = mViews.at(event.mKneeboard - 1);
    }
  }

  const bool isPrimaryView =
    !kneeboard || mViews.empty() || (kneeboard == mViews.front());

  if (isPrimaryView) {
    bool vrChanged = false;
    auto vrSettings = mSettings.mVR;
    auto& hf = vrSettings.mHeadFollow;
  if (
    event.mFollowMode
    && *event.mFollowMode <= static_cast<uint8_t>(VRFollowMode::RightHand)) {
    hf.mMode = static_cast<VRFollowMode>(*event.mFollowMode);
    vrChanged = true;
  }
  if (event.mPinToHand) {
    hf.mPinToHand = *event.mPinToHand;
    vrChanged = true;
  }
  if (event.mPinnedHand) {
    hf.mPinnedHand = (*event.mPinnedHand == 1u) ? 1u : 0u;
    vrChanged = true;
  }
  if (event.mHeadOffsetX) {
    hf.mHeadOffsetX = std::clamp(*event.mHeadOffsetX, -0.9f, 0.9f);
    vrChanged = true;
  }
  if (event.mHeadOffsetY) {
    hf.mHeadOffsetY = std::clamp(*event.mHeadOffsetY, -0.65f, 0.65f);
    vrChanged = true;
  }
  if (event.mHeadOffsetZ) {
    hf.mHeadOffsetZ = std::clamp(*event.mHeadOffsetZ, -1.35f, -0.20f);
    vrChanged = true;
  }
  if (event.mHeadPitchDeg) {
    hf.mHeadPitchDeg = std::clamp(*event.mHeadPitchDeg, -65.0f, 65.0f);
    vrChanged = true;
  }
  if (event.mHeadYawDeg) {
    hf.mHeadYawDeg = std::clamp(*event.mHeadYawDeg, -80.0f, 80.0f);
    vrChanged = true;
  }
  if (event.mHandOffsetX) {
    hf.mHandOffsetX = std::clamp(*event.mHandOffsetX, -0.65f, 0.65f);
    vrChanged = true;
  }
  if (event.mHandOffsetY) {
    hf.mHandOffsetY = std::clamp(*event.mHandOffsetY, -0.45f, 0.65f);
    vrChanged = true;
  }
  if (event.mHandOffsetZ) {
    hf.mHandOffsetZ = std::clamp(*event.mHandOffsetZ, -0.65f, 0.65f);
    vrChanged = true;
  }
  if (event.mHandPitchDeg) {
    hf.mHandPitchDeg = std::clamp(*event.mHandPitchDeg, -180.0f, 180.0f);
    vrChanged = true;
  }
  if (event.mHandForwardX || event.mHandForwardY || event.mHandForwardZ) {
    const float fx = event.mHandForwardX.value_or(hf.mHandForwardX);
    const float fy = event.mHandForwardY.value_or(hf.mHandForwardY);
    const float fz = event.mHandForwardZ.value_or(hf.mHandForwardZ);
    const float len = std::hypot(fx, std::hypot(fy, fz));
    if (len > 1e-4f) {
      hf.mHandForwardX = fx / len;
      hf.mHandForwardY = fy / len;
      hf.mHandForwardZ = fz / len;
    } else {
      hf.mHandForwardX = 0.0f;
      hf.mHandForwardY = 0.0f;
      hf.mHandForwardZ = 1.0f;
    }
    vrChanged = true;
  }
    if (vrChanged) {
      co_await this->SetVRSettings(vrSettings);
    }
  }

  if (!kneeboard) {
    co_return;
  }

  auto viewsSettings = mSettings.mViews;
  auto view = std::ranges::find(
    viewsSettings.mViews, kneeboard->GetPersistentGUID(), &ViewSettings::mGuid);
  if (
    view == viewsSettings.mViews.end()
    || view->mVR.GetType() != ViewVRSettings::Type::Independent) {
    co_return;
  }

  auto viewCfg = view->mVR.GetIndependentSettings();
  bool viewChanged = false;
  if (event.mX) {
    viewCfg.mPose.mX = std::clamp(*event.mX, -1.6f, 1.6f);
    viewChanged = true;
  }
  if (event.mEyeY) {
    viewCfg.mPose.mEyeY = std::clamp(*event.mEyeY, -1.2f, 0.9f);
    viewChanged = true;
  }
  if (event.mZ) {
    viewCfg.mPose.mZ = std::clamp(*event.mZ, -1.6f, 0.8f);
    viewChanged = true;
  }
  if (event.mRX) {
    viewCfg.mPose.mRX =
      std::remainder(*event.mRX, 2 * std::numbers::pi_v<float>);
    viewChanged = true;
  }
  if (event.mRY) {
    viewCfg.mPose.mRY =
      std::remainder(*event.mRY, 2 * std::numbers::pi_v<float>);
    viewChanged = true;
  }
  if (event.mRZ) {
    viewCfg.mPose.mRZ =
      std::remainder(*event.mRZ, 2 * std::numbers::pi_v<float>);
    viewChanged = true;
  }
  if (event.mMaxWidth) {
    viewCfg.mMaximumPhysicalSize.mWidth =
      std::clamp(*event.mMaxWidth, 0.10f, 0.85f);
    viewChanged = true;
  }
  if (event.mMaxHeight) {
    viewCfg.mMaximumPhysicalSize.mHeight =
      std::clamp(*event.mMaxHeight, 0.10f, 0.85f);
    viewChanged = true;
  }
  if (viewChanged) {
    view->mVR.SetIndependentSettings(viewCfg);
    co_await this->SetViewsSettings(viewsSettings);
  }
}

task<void> KneeboardState::VRContentPointer(
  const VRContentPointerEvent& event) {
  if (!std::isfinite(event.mU) || !std::isfinite(event.mV)) {
    co_return;
  }

  std::shared_ptr<KneeboardView> kneeboard;
  if (event.mLayerID != 0) {
    for (const auto& v : mViews) {
      if (v && v->GetRuntimeID().GetTemporaryValue() == event.mLayerID) {
        kneeboard = v;
        break;
      }
    }
  }
  if (!kneeboard) {
    if (event.mKneeboard == 0) {
      kneeboard = GetActiveInGameView();
    } else if (event.mKneeboard <= mViews.size()) {
      kneeboard = mViews.at(event.mKneeboard - 1);
    }
  }
  if (!kneeboard) {
    co_return;
  }

  CursorEvent ce {};
  ce.mSource = CursorSource::WindowPointer;
  if (event.mAction == VRContentPointerEvent::Action::Leave) {
    ce.mTouchState = CursorTouchState::NotNearSurface;
    kneeboard->PostCursorEvent(ce);
    co_return;
  }

  ce.mTouchState = (event.mButtons != 0u)
    ? CursorTouchState::TouchingSurface
    : CursorTouchState::NearSurface;
  ce.mX = std::clamp(event.mU, 0.0f, 1.0f);
  ce.mY = std::clamp(event.mV, 0.0f, 1.0f);
  ce.mPressure = (event.mButtons != 0u) ? 1.0f : 0.0f;
  ce.mButtons = event.mButtons;
  ce.mWheelDeltaY = std::clamp(event.mWheelDeltaY, -1200, 1200);
  ce.mWheelDeltaX = std::clamp(event.mWheelDeltaX, -1200, 1200);
  kneeboard->PostCursorEvent(ce);
}

task<void> KneeboardState::HandleVRWindowInput(
  const VRWindowInputEvent& event) {
  if (event.mAction == VRWindowInputEvent::Action::SetKeyboardState) {
    const bool changed =
      (mVRKeyboardRu != event.mKeyboardRu)
      || (mVRKeyboardShift != event.mKeyboardShift);
    mVRKeyboardRu = event.mKeyboardRu;
    mVRKeyboardShift = event.mKeyboardShift;
    if (changed) {
      this->SetRepaintNeeded();
    }
    co_return;
  }

  // Route 3D VR keyboard typing into the Tabs Manager URL bar when "+ Web" mode is active
  if (mVRTabMenu.mOpen && mVRTabMenu.mMode == 2u) {
    auto popUtf8Char = [](std::string& str) {
      while (!str.empty()) {
        const unsigned char c = static_cast<unsigned char>(str.back());
        str.pop_back();
        if ((c & 0xC0u) != 0x80u) {
          break;
        }
      }
    };
    if (event.mAction == VRWindowInputEvent::Action::SendText) {
      if (!event.mText.empty() && mVRTabMenu.mWebUrl.size() < 240u) {
        mVRTabMenu.mWebUrl += event.mText;
        this->SetRepaintNeeded();
      }
      co_return;
    }
    if (event.mAction == VRWindowInputEvent::Action::SendKey) {
      const uint16_t vk = static_cast<uint16_t>(event.mVirtualKey);
      const bool ctrl = (event.mModifiers & 0x02u) != 0u;
      if (vk == VK_BACK) {
        popUtf8Char(mVRTabMenu.mWebUrl);
        this->SetRepaintNeeded();
      } else if (vk == VK_RETURN) {
        co_await this->CreateVRTabMenuBrowserTab(mVRTabMenu.mWebUrl);
      } else if (vk == VK_ESCAPE) {
        mVRTabMenu.mWebUrl = "https://";
        this->SetRepaintNeeded();
      } else if (ctrl && vk == 'V') {
        if (OpenClipboard(nullptr)) {
          const scope_exit closeCb([]() { CloseClipboard(); });
          if (HANDLE hData = GetClipboardData(CF_UNICODETEXT)) {
            if (const wchar_t* wText = static_cast<const wchar_t*>(GlobalLock(hData))) {
              const scope_exit unlockCb([hData]() { GlobalUnlock(hData); });
              const int len = WideCharToMultiByte(
                CP_UTF8, 0, wText, -1, nullptr, 0, nullptr, nullptr);
              if (len > 1) {
                std::string utf8(static_cast<size_t>(len - 1), '\0');
                WideCharToMultiByte(
                  CP_UTF8, 0, wText, -1, utf8.data(), len - 1, nullptr, nullptr);
                std::erase_if(utf8, [](char ch) { return ch == '\r' || ch == '\n'; });
                if (!utf8.empty()) {
                  if (utf8.find("://") != std::string::npos) {
                    mVRTabMenu.mWebUrl = utf8.substr(0, 240u);
                  } else if (mVRTabMenu.mWebUrl.size() < 240u) {
                    mVRTabMenu.mWebUrl += utf8.substr(0, 240u - mVRTabMenu.mWebUrl.size());
                  }
                  this->SetRepaintNeeded();
                }
              }
            }
          }
        }
      }
      co_return;
    }
    co_return;
  }

  std::shared_ptr<KneeboardView> kneeboard;
  if (event.mLayerID != 0) {
    for (const auto& v : mViews) {
      if (v && v->GetRuntimeID().GetTemporaryValue() == event.mLayerID) {
        kneeboard = v;
        break;
      }
    }
  }
  if (!kneeboard) {
    if (event.mKneeboard == 0) {
      kneeboard = GetActiveInGameView();
    } else if (event.mKneeboard <= mViews.size()) {
      kneeboard = mViews.at(event.mKneeboard - 1);
    }
  }
  if (!kneeboard) {
    co_return;
  }

  const auto currentTab = kneeboard->GetCurrentTab().lock();
  if (!currentTab) {
    co_return;
  }

  if (auto winTab = std::dynamic_pointer_cast<WindowCaptureTab>(currentTab)) {
    switch (event.mAction) {
      case VRWindowInputEvent::Action::SendText:
        winTab->SendTextInput(event.mText);
        break;
      case VRWindowInputEvent::Action::SendKey:
        winTab->SendKeyInput(
          static_cast<uint16_t>(event.mVirtualKey),
          static_cast<uint8_t>(event.mModifiers));
        break;
      case VRWindowInputEvent::Action::ToggleFocus:
        mVRKeyboardFocusActive = winTab->ToggleFocusForTyping();
        this->SetRepaintNeeded();
        break;
      default:
        break;
    }
    co_return;
  }

  if (auto browserTab = std::dynamic_pointer_cast<BrowserTab>(currentTab)) {
    const auto viewId = kneeboard->GetRuntimeID();
    switch (event.mAction) {
      case VRWindowInputEvent::Action::SendText:
        browserTab->SendTextInput(viewId, event.mText);
        break;
      case VRWindowInputEvent::Action::SendKey:
        browserTab->SendKeyInput(
          viewId,
          static_cast<uint16_t>(event.mVirtualKey),
          static_cast<uint8_t>(event.mModifiers));
        break;
      default:
        break;
    }
    co_return;
  }
}

task<void> KneeboardState::ManageVROverlay(
  const VROverlayManageEvent& event) {
  auto viewsSettings = mSettings.mViews;

  if (event.mAction == VROverlayManageEvent::Action::CloseOverlay) {
    std::shared_ptr<KneeboardView> targetView;
    if (event.mLayerID != 0) {
      for (const auto& v : mViews) {
        if (v && v->GetRuntimeID().GetTemporaryValue() == event.mLayerID) {
          targetView = v;
          break;
        }
      }
    }
    if (!targetView) {
      if (event.mKneeboard == 0) {
        targetView = GetActiveInGameView();
      } else if (event.mKneeboard <= mViews.size()) {
        targetView = mViews.at(event.mKneeboard - 1);
      }
    }
    if (!targetView) {
      co_return;
    }
    auto it = std::ranges::find(
      viewsSettings.mViews,
      targetView->GetPersistentGUID(),
      &ViewSettings::mGuid);
    if (it == viewsSettings.mViews.end()) {
      co_return;
    }
    if (viewsSettings.mViews.size() <= 1) {
      co_return;
    }
    viewsSettings.mViews.erase(it);
    co_await this->SetViewsSettings(viewsSettings);
    co_return;
  }

  // Action::SpawnNextTab: add a new simultaneous VR overlay from created tabs
  // Keep total overlays <= 6 so content layers + 5 gizmo atlas slots stay safely below MaxViewCount (16)
  constexpr size_t kMaxSimultaneousVROverlays = 6;
  if (
    viewsSettings.mViews.size() >= kMaxSimultaneousVROverlays
    || viewsSettings.mViews.size() >= MaxViewCount) {
    dprint(
      "ManageVROverlay: reached safe simultaneous VR overlay limit ({})",
      kMaxSimultaneousVROverlays);
    co_return;
  }
  const auto tabs = mTabsList ? mTabsList->GetTabs() : std::vector<std::shared_ptr<ITab>> {};
  if (tabs.empty()) {
    co_return;
  }
  std::vector<winrt::guid> usedTabIds;
  for (const auto& v : mViews) {
    if (v) {
      if (const auto cur = v->GetCurrentTab().lock()) {
        usedTabIds.push_back(cur->GetPersistentID());
      }
    }
  }
  std::shared_ptr<ITab> chosenTab;
  for (const auto& t : tabs) {
    if (std::ranges::find(usedTabIds, t->GetPersistentID()) == usedTabIds.end()) {
      chosenTab = t;
      break;
    }
  }
  if (!chosenTab) {
    chosenTab = tabs.at(viewsSettings.mViews.size() % tabs.size());
  }

  IndependentViewVRSettings indCfg {};
  if (!viewsSettings.mViews.empty()) {
    const auto& refView = viewsSettings.mViews.front();
    if (refView.mVR.GetType() == ViewVRSettings::Type::Independent) {
      indCfg = refView.mVR.GetIndependentSettings();
    }
  }
  const size_t slotIdx = viewsSettings.mViews.size();
  static constexpr std::array<std::pair<float, float>, 6> kStaggerOffsets {{
    {0.00f, 0.00f},
    {0.34f, -0.22f},
    {-0.34f, 0.22f},
    {0.64f, -0.38f},
    {-0.64f, 0.38f},
    {0.00f, 0.00f},
  }};
  const auto [dx, dry] = kStaggerOffsets.at(slotIdx % kStaggerOffsets.size());
  if (
    event.mSpawnX && event.mSpawnEyeY && event.mSpawnZ
    && std::isfinite(*event.mSpawnX) && std::isfinite(*event.mSpawnEyeY)
    && std::isfinite(*event.mSpawnZ)) {
    indCfg.mPose.mX = std::clamp(*event.mSpawnX, -1.5f, 1.5f);
    indCfg.mPose.mEyeY = std::clamp(*event.mSpawnEyeY, -1.1f, 0.8f);
    indCfg.mPose.mZ = std::clamp(*event.mSpawnZ, -1.5f, 0.6f);
    if (event.mSpawnRX && std::isfinite(*event.mSpawnRX)) {
      indCfg.mPose.mRX = *event.mSpawnRX;
    }
    if (event.mSpawnRY && std::isfinite(*event.mSpawnRY)) {
      indCfg.mPose.mRY = *event.mSpawnRY;
    }
    if (event.mSpawnRZ && std::isfinite(*event.mSpawnRZ)) {
      indCfg.mPose.mRZ = *event.mSpawnRZ;
    }
  } else {
    indCfg.mPose.mX = std::clamp(indCfg.mPose.mX + dx, -1.5f, 1.5f);
    indCfg.mPose.mRY = indCfg.mPose.mRY + dry;
  }

  ViewSettings nextView {};
  nextView.mName = std::format(
    "{} #{}", chosenTab->GetTitle(), viewsSettings.mViews.size() + 1);
  nextView.mDefaultTabID = chosenTab->GetPersistentID();
  nextView.mVR = ViewVRSettings::Independent(indCfg);
  nextView.mVR.mEnabled = true;
  viewsSettings.mViews.push_back(std::move(nextView));
  co_await this->SetViewsSettings(viewsSettings);
}

task<void> KneeboardState::SpawnNewVROverlayWithTab(
  std::shared_ptr<ITab> chosenTab,
  const std::optional<VRPose>& spawnPose) {
  if (!chosenTab) {
    co_return;
  }
  auto viewsSettings = mSettings.mViews;
  // Keep total overlays <= 6 so content layers + 5 gizmo atlas slots stay safely below MaxViewCount (16)
  constexpr size_t kMaxSimultaneousVROverlays = 6;
  if (
    viewsSettings.mViews.size() >= kMaxSimultaneousVROverlays
    || viewsSettings.mViews.size() >= MaxViewCount) {
    dprint(
      "SpawnNewVROverlayWithTab: reached safe simultaneous VR overlay limit ({})",
      kMaxSimultaneousVROverlays);
    co_return;
  }

  IndependentViewVRSettings indCfg {};
  if (!viewsSettings.mViews.empty()) {
    const auto& refView = viewsSettings.mViews.front();
    if (refView.mVR.GetType() == ViewVRSettings::Type::Independent) {
      indCfg = refView.mVR.GetIndependentSettings();
    }
  }
  const size_t slotIdx = viewsSettings.mViews.size();
  static constexpr std::array<std::pair<float, float>, 6> kStaggerOffsets {{
    {0.00f, 0.00f},
    {0.34f, -0.22f},
    {-0.34f, 0.22f},
    {0.64f, -0.38f},
    {-0.64f, 0.38f},
    {0.00f, 0.00f},
  }};
  const auto [dx, dry] = kStaggerOffsets.at(slotIdx % kStaggerOffsets.size());
  if (spawnPose) {
    indCfg.mPose = *spawnPose;
  } else {
    indCfg.mPose.mX = std::clamp(indCfg.mPose.mX + dx, -1.5f, 1.5f);
    indCfg.mPose.mRY = indCfg.mPose.mRY + dry;
  }

  ViewSettings nextView {};
  nextView.mName = std::format(
    "{} #{}", chosenTab->GetTitle(), viewsSettings.mViews.size() + 1);
  nextView.mDefaultTabID = chosenTab->GetPersistentID();
  nextView.mVR = ViewVRSettings::Independent(indCfg);
  nextView.mVR.mEnabled = true;
  viewsSettings.mViews.push_back(std::move(nextView));
  co_await this->SetViewsSettings(viewsSettings);
}

void KneeboardState::RefreshVRTabMenuWindows() {
  mVRTabMenu.mCachedWindows.clear();
  const auto windows = WindowCaptureTab::GetTopLevelWindows();
  mVRTabMenu.mCachedWindows.reserve(windows.size());
  for (const auto& [hwnd, spec] : windows) {
    if (!hwnd || hwnd == mHwnd || spec.mTitle.empty()) {
      continue;
    }
    VRTabMenuWindowEntry entry {};
    entry.mHwnd = hwnd;
    entry.mTitle = spec.mTitle;
    entry.mWindowClass = spec.mWindowClass;
    entry.mExecutablePathPattern = spec.mExecutablePathPattern;
    entry.mExecutableLastSeenPath = spec.mExecutableLastSeenPath;
    entry.mExeName = spec.mExecutableLastSeenPath.filename().string();
    if (entry.mExeName.empty()) {
      entry.mExeName = "window";
    }
    mVRTabMenu.mCachedWindows.push_back(std::move(entry));
  }
  const auto toLower = [](std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const unsigned char c : s) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
  };
  std::ranges::sort(
    mVRTabMenu.mCachedWindows,
    [&](const VRTabMenuWindowEntry& a, const VRTabMenuWindowEntry& b) {
      const auto aExe = toLower(a.mExeName);
      const auto bExe = toLower(b.mExeName);
      if (aExe != bExe) {
        return aExe < bExe;
      }
      return toLower(a.mTitle) < toLower(b.mTitle);
    });
}

task<void> KneeboardState::CreateVRTabMenuBrowserTab(std::string url) {
  while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front()))) {
    url.erase(url.begin());
  }
  while (!url.empty() && std::isspace(static_cast<unsigned char>(url.back()))) {
    url.pop_back();
  }
  if (url.empty() || url == "https://" || url == "http://") {
    co_return;
  }
  if (url.find("://") == std::string::npos) {
    url = "https://" + url;
  }
  if (!mTabsList) {
    co_return;
  }
  BrowserTab::Settings settings {};
  settings.mURI = url;
  auto newTab = co_await BrowserTab::Create(
    mDXResources, this, random_guid(), {}, settings);
  if (!newTab) {
    co_return;
  }
  const auto existingTabs = mTabsList->GetTabs();
  co_await mTabsList->InsertTab(existingTabs.size(), newTab);

  if (mVRTabMenu.mForNewWindow) {
    const auto spawnPose = mVRTabMenu.mPendingSpawnPose;
    mVRTabMenu.mOpen = false;
    mVRTabMenu.mForNewWindow = false;
    mVRTabMenu.mMode = 0;
    mVRTabMenu.mPage = 0;
    mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
    mVRTabMenu.mPendingSpawnPose = std::nullopt;
    mVRTabMenu.mWebUrl = "https://";
    co_await this->SpawnNewVROverlayWithTab(newTab, spawnPose);
    this->SetRepaintNeeded();
    co_return;
  }

  std::shared_ptr<KneeboardView> targetView;
  if (mVRTabMenu.mTargetLayerID != 0) {
    for (const auto& v : mViews) {
      if (v && v->GetRuntimeID().GetTemporaryValue() == mVRTabMenu.mTargetLayerID) {
        targetView = v;
        break;
      }
    }
  }
  if (!targetView) {
    if (mVRTabMenu.mTargetKneeboard == 0) {
      targetView = GetActiveInGameView();
    } else if (mVRTabMenu.mTargetKneeboard <= mViews.size()) {
      targetView = mViews.at(mVRTabMenu.mTargetKneeboard - 1);
    }
  }
  if (targetView) {
    targetView->SetCurrentTabByRuntimeID(newTab->GetRuntimeID());
  }
  mVRTabMenu.mMode = 0;
  mVRTabMenu.mPage = 0;
  mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
  mVRTabMenu.mWebUrl = "https://";
  this->SetRepaintNeeded();
}

task<void> KneeboardState::HandleVRTabMenuEvent(const VRTabMenuEvent& event) {
  if (
    event.mAction == VRTabMenuEvent::Action::Open
    || event.mAction == VRTabMenuEvent::Action::OpenForNewWindow) {
    mVRTabMenu.mOpen = true;
    mVRTabMenu.mForNewWindow =
      (event.mAction == VRTabMenuEvent::Action::OpenForNewWindow);
    mVRTabMenu.mMode = 0;
    mVRTabMenu.mTargetKneeboard = event.mKneeboard;
    mVRTabMenu.mTargetLayerID = event.mLayerID;
    mVRTabMenu.mPage = 0;
    mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
    mVRTabMenu.mPendingSpawnPose = std::nullopt;
    if (
      mVRTabMenu.mForNewWindow
      && event.mSpawnX && event.mSpawnEyeY && event.mSpawnZ
      && std::isfinite(*event.mSpawnX) && std::isfinite(*event.mSpawnEyeY)
      && std::isfinite(*event.mSpawnZ)) {
      VRPose p {};
      p.mX = std::clamp(*event.mSpawnX, -1.5f, 1.5f);
      p.mEyeY = std::clamp(*event.mSpawnEyeY, -1.1f, 0.8f);
      p.mZ = std::clamp(*event.mSpawnZ, -1.5f, 0.6f);
      if (event.mSpawnRX && std::isfinite(*event.mSpawnRX)) {
        p.mRX = *event.mSpawnRX;
      }
      if (event.mSpawnRY && std::isfinite(*event.mSpawnRY)) {
        p.mRY = *event.mSpawnRY;
      }
      if (event.mSpawnRZ && std::isfinite(*event.mSpawnRZ)) {
        p.mRZ = *event.mSpawnRZ;
      }
      mVRTabMenu.mPendingSpawnPose = p;
    }
    this->SetRepaintNeeded();
    co_return;
  }
  if (event.mAction == VRTabMenuEvent::Action::Close) {
    mVRTabMenu.mOpen = false;
    mVRTabMenu.mForNewWindow = false;
    mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
    mVRTabMenu.mPendingSpawnPose = std::nullopt;
    this->SetRepaintNeeded();
    co_return;
  }

  // Action::Click
  if (event.mLayerID != 0) {
    mVRTabMenu.mTargetLayerID = event.mLayerID;
  }
  if (event.mKneeboard != 0) {
    mVRTabMenu.mTargetKneeboard = event.mKneeboard;
  }
  const float u = std::clamp(event.mU, 0.0f, 1.0f);
  const float v = std::clamp(event.mV, 0.0f, 1.0f);

  auto resolveTargetView = [this]() -> std::shared_ptr<KneeboardView> {
    if (mVRTabMenu.mTargetLayerID != 0) {
      for (const auto& view : mViews) {
        if (view && view->GetRuntimeID().GetTemporaryValue() == mVRTabMenu.mTargetLayerID) {
          return view;
        }
      }
    }
    if (mVRTabMenu.mTargetKneeboard == 0) {
      return GetActiveInGameView();
    }
    if (mVRTabMenu.mTargetKneeboard <= mViews.size()) {
      return mViews.at(mVRTabMenu.mTargetKneeboard - 1);
    }
    return GetActiveInGameView();
  };

  // Header bar [v: 0.02..0.16]
  if (v >= 0.02f && v <= 0.16f) {
    if (u >= 0.02f && u <= 0.28f) {
      mVRTabMenu.mMode = 0;
      mVRTabMenu.mPage = 0;
      mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
      this->SetRepaintNeeded();
      co_return;
    }
    if (u >= 0.295f && u <= 0.565f) {
      mVRTabMenu.mMode = 1;
      mVRTabMenu.mPage = 0;
      mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
      this->RefreshVRTabMenuWindows();
      this->SetRepaintNeeded();
      co_return;
    }
    if (u >= 0.58f && u <= 0.84f) {
      mVRTabMenu.mMode = 2;
      mVRTabMenu.mPage = 0;
      mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
      this->SetRepaintNeeded();
      co_return;
    }
    if (u >= 0.86f && u <= 0.98f) {
      mVRTabMenu.mOpen = false;
      mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
      this->SetRepaintNeeded();
      co_return;
    }
    co_return;
  }

  constexpr size_t kRowsPerPage = 5;

  // Mode 0: My Tabs (select or 2-tap delete)
  if (mVRTabMenu.mMode == 0u) {
    const auto tabs = mTabsList ? mTabsList->GetTabs() : std::vector<std::shared_ptr<ITab>> {};
    const size_t totalPages = (std::max)(size_t {1}, (tabs.size() + kRowsPerPage - 1) / kRowsPerPage);
    if (mVRTabMenu.mPage >= totalPages) {
      mVRTabMenu.mPage = totalPages - 1;
    }
    for (size_t r = 0; r < kRowsPerPage; ++r) {
      const float rv0 = 0.19f + static_cast<float>(r) * 0.13f;
      const float rv1 = rv0 + 0.114f;
      if (v >= rv0 && v <= rv1) {
        const size_t idx = mVRTabMenu.mPage * kRowsPerPage + r;
        if (idx >= tabs.size()) {
          co_return;
        }
        if (u >= 0.02f && u <= 0.835f) {
          mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
          if (mVRTabMenu.mForNewWindow) {
            const auto spawnPose = mVRTabMenu.mPendingSpawnPose;
            mVRTabMenu.mOpen = false;
            mVRTabMenu.mForNewWindow = false;
            mVRTabMenu.mMode = 0;
            mVRTabMenu.mPage = 0;
            mVRTabMenu.mPendingSpawnPose = std::nullopt;
            co_await this->SpawnNewVROverlayWithTab(tabs.at(idx), spawnPose);
          } else if (auto targetView = resolveTargetView()) {
            targetView->SetCurrentTabByRuntimeID(tabs.at(idx)->GetRuntimeID());
          }
          this->SetRepaintNeeded();
          co_return;
        }
        if (u >= 0.85f && u <= 0.98f) {
          if (tabs.size() <= 1 || !mTabsList) {
            mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
            this->SetRepaintNeeded();
            co_return;
          }
          if (mVRTabMenu.mPendingDeleteTabIndex && *mVRTabMenu.mPendingDeleteTabIndex == idx) {
            mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
            co_await mTabsList->RemoveTab(idx);
            const auto afterTabs = mTabsList->GetTabs();
            const size_t afterPages = (std::max)(size_t {1}, (afterTabs.size() + kRowsPerPage - 1) / kRowsPerPage);
            if (mVRTabMenu.mPage >= afterPages) {
              mVRTabMenu.mPage = afterPages - 1;
            }
          } else {
            mVRTabMenu.mPendingDeleteTabIndex = idx;
          }
          this->SetRepaintNeeded();
          co_return;
        }
        co_return;
      }
    }
    if (v >= 0.86f && v <= 0.97f) {
      if (u >= 0.02f && u <= 0.24f && mVRTabMenu.mPage > 0) {
        --mVRTabMenu.mPage;
        mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
        this->SetRepaintNeeded();
      } else if (u >= 0.76f && u <= 0.98f && (mVRTabMenu.mPage + 1) < totalPages) {
        ++mVRTabMenu.mPage;
        mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
        this->SetRepaintNeeded();
      }
    }
    co_return;
  }

  // Mode 1: + Window (create interactive WindowCaptureTab from live desktop windows)
  if (mVRTabMenu.mMode == 1u) {
    const size_t totalPages = (std::max)(
      size_t {1}, (mVRTabMenu.mCachedWindows.size() + kRowsPerPage - 1) / kRowsPerPage);
    if (mVRTabMenu.mPage >= totalPages) {
      mVRTabMenu.mPage = totalPages - 1;
    }
    for (size_t r = 0; r < kRowsPerPage; ++r) {
      const float rv0 = 0.19f + static_cast<float>(r) * 0.13f;
      const float rv1 = rv0 + 0.114f;
      if (v >= rv0 && v <= rv1 && u >= 0.02f && u <= 0.98f) {
        const size_t idx = mVRTabMenu.mPage * kRowsPerPage + r;
        if (idx >= mVRTabMenu.mCachedWindows.size() || !mTabsList) {
          co_return;
        }
        const auto entry = mVRTabMenu.mCachedWindows.at(idx);
        WindowCaptureTab::WindowSpecification baseSpec {};
        if (const auto liveSpec = WindowCaptureTab::GetWindowSpecification(entry.mHwnd)) {
          baseSpec = *liveSpec;
        } else {
          baseSpec.mExecutablePathPattern = entry.mExecutablePathPattern;
          baseSpec.mExecutableLastSeenPath = entry.mExecutableLastSeenPath;
          baseSpec.mWindowClass = entry.mWindowClass;
          baseSpec.mTitle = entry.mTitle;
        }
        WindowCaptureTab::MatchSpecification matchSpec {baseSpec};
        if (
          baseSpec.mWindowClass.starts_with("HwndWrapper[")
          || baseSpec.mWindowClass.starts_with("WindowsForms")) {
          matchSpec.mMatchWindowClass = false;
          matchSpec.mMatchTitle =
            WindowCaptureTab::MatchSpecification::TitleMatchKind::Exact;
        }
        static const std::unordered_set<std::string_view> kAlwaysMatchTitle {
          "RacelabApps.exe",
          "iOverlay.exe",
        };
        if (kAlwaysMatchTitle.contains(
              baseSpec.mExecutableLastSeenPath.filename().string())) {
          matchSpec.mMatchTitle =
            WindowCaptureTab::MatchSpecification::TitleMatchKind::Exact;
        }
        if (baseSpec.mWindowClass == "Chrome_WidgetWin_1") {
          matchSpec.mExecutablePathPattern = std::regex_replace(
            matchSpec.mExecutablePathPattern,
            std::regex {"\\\\app-\\d+\\.\\d+\\.\\d+\\\\([^/]+\\.exe)$"},
            "\\\\app-*\\\\\\1",
            std::regex_constants::format_sed);
        }
        auto newTab = WindowCaptureTab::Create(mDXResources, this, matchSpec);
        if (newTab) {
          const auto existingTabs = mTabsList->GetTabs();
          co_await mTabsList->InsertTab(existingTabs.size(), newTab);
          if (mVRTabMenu.mForNewWindow) {
            const auto spawnPose = mVRTabMenu.mPendingSpawnPose;
            mVRTabMenu.mOpen = false;
            mVRTabMenu.mForNewWindow = false;
            mVRTabMenu.mMode = 0;
            mVRTabMenu.mPage = 0;
            mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
            mVRTabMenu.mPendingSpawnPose = std::nullopt;
            co_await this->SpawnNewVROverlayWithTab(newTab, spawnPose);
          } else {
            if (auto targetView = resolveTargetView()) {
              targetView->SetCurrentTabByRuntimeID(newTab->GetRuntimeID());
            }
            mVRTabMenu.mMode = 0;
            mVRTabMenu.mPage = 0;
            mVRTabMenu.mPendingDeleteTabIndex = std::nullopt;
          }
          this->SetRepaintNeeded();
        }
        co_return;
      }
    }
    if (v >= 0.86f && v <= 0.97f) {
      if (u >= 0.02f && u <= 0.24f && mVRTabMenu.mPage > 0) {
        --mVRTabMenu.mPage;
        this->SetRepaintNeeded();
      } else if (u >= 0.26f && u <= 0.52f) {
        this->RefreshVRTabMenuWindows();
        mVRTabMenu.mPage = 0;
        this->SetRepaintNeeded();
      } else if (u >= 0.76f && u <= 0.98f && (mVRTabMenu.mPage + 1) < totalPages) {
        ++mVRTabMenu.mPage;
        this->SetRepaintNeeded();
      }
    }
    co_return;
  }

  // Mode 2: + Web (URL bar + Go+ + 6 one-click web presets)
  if (v >= 0.20f && v <= 0.35f) {
    if (u >= 0.86f && u <= 0.98f) {
      co_await this->CreateVRTabMenuBrowserTab(mVRTabMenu.mWebUrl);
    }
    co_return;
  }
  static constexpr std::array<std::pair<float, float>, 2> kPresetRows {{
    {0.40f, 0.64f},
    {0.68f, 0.92f},
  }};
  static constexpr std::array<std::pair<float, float>, 3> kPresetCols {{
    {0.02f, 0.325f},
    {0.345f, 0.655f},
    {0.675f, 0.98f},
  }};
  static constexpr std::array<const char*, 6> kPresetUrls {{
    "https://www.google.com",
    "https://www.youtube.com",
    "https://www.twitch.tv",
    "https://discord.com/app",
    "https://web.telegram.org",
    "https://en.wikipedia.org",
  }};
  for (size_t r = 0; r < kPresetRows.size(); ++r) {
    if (v >= kPresetRows[r].first && v <= kPresetRows[r].second) {
      for (size_t c = 0; c < kPresetCols.size(); ++c) {
        if (u >= kPresetCols[c].first && u <= kPresetCols[c].second) {
          co_await this->CreateVRTabMenuBrowserTab(kPresetUrls[r * 3 + c]);
          co_return;
        }
      }
    }
  }
}

task<void> KneeboardState::ChangeVRViewVisibility(
  uint8_t kneeboardIndex,
  UserAction action) {
  // The active view is always visible: showing it does nothing, toggling hides
  if (kneeboardIndex == 0 && action != UserAction::HIDE) {
    dprint(
      "Ignoring {} for the active kneeboard; a kneeboard number is required",
      to_string(action));
    co_return;
  }

  if (
    action == UserAction::TOGGLE_VISIBILITY
    && co_await this->ShowAllViewsIfAllHidden()) {
    co_return;
  }

  std::shared_ptr<KneeboardView> kneeboard;
  if (kneeboardIndex == 0) {
    kneeboard = GetActiveInGameView();
  } else if (kneeboardIndex <= mViews.size()) {
    kneeboard = mViews.at(kneeboardIndex - 1);
  }
  if (!kneeboard) {
    dprint("Can not change visibility of kneeboard {}", kneeboardIndex);
    co_return;
  }

  auto viewsSettings = mSettings.mViews;
  auto view = std::ranges::find(
    viewsSettings.mViews, kneeboard->GetPersistentGUID(), &ViewSettings::mGuid);
  if (view == viewsSettings.mViews.end()) {
    dprint("Kneeboard {} is not in the settings", kneeboardIndex);
    co_return;
  }

  const bool visible = (action == UserAction::SHOW)
    || (action == UserAction::TOGGLE_VISIBILITY && !view->mVR.mEnabled);
  if (visible == view->mVR.mEnabled) {
    co_return;
  }
  view->mVR.mEnabled = visible;
  co_await this->SetViewsSettings(viewsSettings);
}

task<bool> KneeboardState::ShowAllViewsIfAllHidden() {
  auto viewsSettings = mSettings.mViews;
  auto& views = viewsSettings.mViews;
  if (views.empty() || std::ranges::any_of(views, [](const auto& view) {
        return view.mVR.mEnabled;
      })) {
    co_return false;
  }
  dprint("Every view is hidden in VR; showing all of them");
  for (auto& view: views) {
    view.mVR.mEnabled = true;
  }
  co_await this->SetViewsSettings(viewsSettings);
  co_return true;
}

task<void> KneeboardState::SetVRViewOpacity(
  const SetVRViewOpacityEvent& event) {
  std::shared_ptr<KneeboardView> kneeboard;
  if (event.mKneeboard == 0) {
    kneeboard = GetActiveInGameView();
  } else if (event.mKneeboard <= mViews.size()) {
    kneeboard = mViews.at(event.mKneeboard - 1);
  }
  if (!kneeboard) {
    dprint("SetVRViewOpacity: kneeboard {} does not exist", event.mKneeboard);
    co_return;
  }

  if (!std::isfinite(event.mValue)) {
    dprint("SetVRViewOpacity: ignoring event with a non-finite value");
    co_return;
  }

  auto viewsSettings = mSettings.mViews;
  auto view = std::ranges::find(
    viewsSettings.mViews, kneeboard->GetPersistentGUID(), &ViewSettings::mGuid);
  // A mirror has no independent opacity; it inherits the view it mirrors.
  if (
    view == viewsSettings.mViews.end()
    || view->mVR.GetType() != ViewVRSettings::Type::Independent) {
    dprint(
      "SetVRViewOpacity: kneeboard {} does not have its own VR settings",
      event.mKneeboard);
    co_return;
  }

  auto config = view->mVR.GetIndependentSettings();
  const auto apply = [&event](float& value) {
    using Action = SetVRViewOpacityEvent::Action;
    value = std::clamp(
      (event.mAction == Action::Add) ? (value + event.mValue) : event.mValue,
      0.0f,
      1.0f);
  };
  using Target = SetVRViewOpacityEvent::Target;
  switch (event.mTarget) {
    case Target::Gaze:
      apply(config.mOpacity.mGaze);
      break;
    case Target::Normal:
      apply(config.mOpacity.mNormal);
      break;
    case Target::Both:
      // Each opacity is changed and clamped on its own, so with `Add`, the
      // gap between them is kept until one of them reaches 0 or 1.
      apply(config.mOpacity.mGaze);
      apply(config.mOpacity.mNormal);
      break;
  }

  if (config.mOpacity == view->mVR.GetIndependentSettings().mOpacity) {
    co_return;
  }
  view->mVR.SetIndependentSettings(config);
  co_await this->SetViewsSettings(viewsSettings);
}

task<void> KneeboardState::SwitchProfile(Direction direction) {
  if (!mProfiles.mEnabled) {
    co_return;
  }
  const auto count = mProfiles.mProfiles.size();
  if (count < 2) {
    co_return;
  }
  const auto profiles = mProfiles.GetSortedProfiles();
  using Profile = ProfileSettings::Profile;
  const auto it =
    std::ranges::find(profiles, mProfiles.mActiveProfile, &Profile::mGuid);
  if (it == profiles.end()) {
    dprint(
      "Current profile '{}' is not in profiles list.",
      mProfiles.mActiveProfile);
    co_return;
  }
  const auto oldIdx = it - profiles.begin();
  const auto nextIdx =
    (direction == Direction::Previous) ? (oldIdx - 1) : (oldIdx + 1);
  if (!mProfiles.mLoopProfiles) {
    if (nextIdx < 0 || nextIdx >= count) {
      dprint("Ignoring profile switch request, looping disabled");
      co_return;
    }
  }

  auto settings = mProfiles;
  settings.mActiveProfile =
    (profiles.begin() + ((nextIdx + count) % count))->mGuid;
  co_await this->SetProfileSettings(settings);
}

bool KneeboardState::IsRepaintNeeded() const { return mNeedsRepaint; }

void KneeboardState::SetRepaintNeeded() {
  VDXROVR_TraceLoggingWrite("KneeboardState::SetRepaintNeeded()");
  mNeedsRepaint = true;
}

void KneeboardState::Repainted() { mNeedsRepaint = false; }

void KneeboardState::lock() {
  if (mUniqueLockThread != std::this_thread::get_id()) {
    mMutex.lock();
    mUniqueLockThread = std::this_thread::get_id();
    VDXROVR_ASSERT(mUniqueLockDepth == 0);
  }
  ++mUniqueLockDepth;
}

bool KneeboardState::try_lock() {
  if (mUniqueLockThread != std::this_thread::get_id()) {
    const auto success = mMutex.try_lock();
    if (!success) {
      return false;
    }
    mUniqueLockThread = std::this_thread::get_id();
    VDXROVR_ASSERT(mUniqueLockDepth == 0);
  }
  ++mUniqueLockDepth;
  return true;
}

void KneeboardState::unlock() {
  VDXROVR_ASSERT(mUniqueLockThread == std::this_thread::get_id());
  VDXROVR_ASSERT(mUniqueLockDepth > 0);
  if (--mUniqueLockDepth == 0) {
    mUniqueLockThread = std::nullopt;
    mMutex.unlock();
  }
}

void KneeboardState::lock_shared() { mMutex.lock_shared(); }

bool KneeboardState::try_lock_shared() { return mMutex.try_lock_shared(); }

void KneeboardState::unlock_shared() { mMutex.unlock_shared(); }

void KneeboardState::InitializeViews() {
  const auto oldViews = mViews;
  const auto count = mSettings.mViews.mViews.size();
  auto tabs = mTabsList->GetTabs();

  mViews.clear();
  for (size_t i = 0; i < count; ++i) {
    const auto& config = mSettings.mViews.mViews.at(i);
    const auto it = std::ranges::find(
      oldViews, config.mGuid, &KneeboardView::GetPersistentGUID);

    if (it != oldViews.end()) {
      mViews.push_back(*it);
    } else {
      mViews.push_back(
        KneeboardView::Create(mDXResources, this, config.mGuid, config.mName));
    }

    auto& view = mViews.back();

    view->SetTabs(tabs);

    if (config.mDefaultTabID != winrt::guid {}) {
      auto tabIt =
        std::ranges::find(tabs, config.mDefaultTabID, &ITab::GetPersistentID);
      if (tabIt != tabs.end()) {
        dprint(
          "Setting view '{}' ({}) to default tab '{}' ({})",
          config.mName,
          config.mGuid,
          (*tabIt)->GetTitle(),
          config.mDefaultTabID);
        view->SetCurrentTabByRuntimeID((*tabIt)->GetRuntimeID());
      } else {
        dprint(
          "Couldn't find default tab {} for view '{}' ({})",
          config.mDefaultTabID,
          config.mName,
          config.mGuid);
      }
    }

    AddEventListener(
      view->evNeedsRepaintEvent,
      std::bind_front(&KneeboardState::SetRepaintNeeded, this));
  }

  bool viewChanged = false;
  if (mInputViewIndex >= count) {
    mInputViewIndex = (count - 1);
    viewChanged = true;
  }
  if (this->EnsureActiveInGameViewIsVisible()) {
    viewChanged = true;
  }

  switch (mSettings.mViews.mAppWindowMode) {
    case AppWindowViewMode::NoDecision:
    case AppWindowViewMode::ActiveView:
      mAppWindowView = {nullptr};
      break;
    case AppWindowViewMode::Independent:
      if (!mAppWindowView) {
        viewChanged = true;
        mAppWindowView = KneeboardView::Create(
          mDXResources,
          this,
          {},
          "VDXROVR internal independent app window view ('sim racing mode')");
        mAppWindowView->SetTabs(this->GetTabsList()->GetTabs());
        AddEventListener(
          mAppWindowView->evNeedsRepaintEvent,
          std::bind_front(&KneeboardState::SetRepaintNeeded, this));
        viewChanged = true;
      }
  }

  if (viewChanged) {
    evActiveViewChangedEvent.Emit();
  }
  this->SetRepaintNeeded();
}

void KneeboardState::BeforeFrame() {
  VDXROVR_TraceLoggingScope("KneeboardState::BeforeFrame()");

  const auto px = SHM::ActiveConsumers::Get().mNonVRPixelSize;
  if (px == mLastNonVRPixelSize) {
    return;
  }
  mLastNonVRPixelSize = px;
  this->SetRepaintNeeded();
}

void KneeboardState::AfterFrame(FramePostEventKind) {
  VDXROVR_TraceLoggingScope("KneeboardState::AfterFrame()");

  const auto newActiveViewID = KneeboardViewID::FromTemporaryValue(
    SHM::ActiveConsumers::Get().mActiveInGameViewID);
  if (!newActiveViewID) {
    return;
  }

  const auto activeView = this->GetActiveInGameView();
  if (activeView && activeView->GetRuntimeID() == newActiveViewID) {
    return;
  }

  this->SetActiveInGameView(newActiveViewID);
}

#define IT(cpptype, name) \
  cpptype KneeboardState::Get##name##Settings() const { \
    return mSettings.m##name; \
  } \
  task<void> KneeboardState::Reset##name##Settings() { \
    auto newSettings = mSettings; \
    newSettings.Reset##name##Section( \
      mProfiles.mDefaultProfile, mProfiles.mActiveProfile); \
    co_await this->Set##name##Settings(newSettings.m##name); \
  }
VDXROVR_SETTINGS_SECTIONS
#undef IT

}// namespace VDXROVR
