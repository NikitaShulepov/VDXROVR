// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once

#include <VDXROVR/HWNDPageSource.hpp>
#include <VDXROVR/ITabWithSettings.hpp>
#include <VDXROVR/PageSourceWithDelegates.hpp>
#include <VDXROVR/TabBase.hpp>

#include <VDXROVR/audited_ptr.hpp>

#include <wil/resource.h>

namespace VDXROVR {

class WindowCaptureTab final : public TabBase,
                               public ITabWithSettings,
                               public PageSourceWithDelegates {
 public:
  struct WindowSpecification {
    std::string mExecutablePathPattern;
    std::filesystem::path mExecutableLastSeenPath;
    std::string mWindowClass;
    std::string mTitle;

    constexpr bool operator==(const WindowSpecification&) const noexcept =
      default;
  };
  struct MatchSpecification : public WindowSpecification {
    enum class TitleMatchKind : uint8_t {
      Ignore = 0,
      Exact = 1,
      Glob = 2,
    };

    TitleMatchKind mMatchTitle {TitleMatchKind::Ignore};
    bool mMatchWindowClass {true};
    bool mMatchExecutable {true};

    constexpr bool operator==(const MatchSpecification&) const noexcept =
      default;
  };
  struct Settings {
    MatchSpecification mSpec {};
    bool mSendInput = true;
    HWNDPageSource::Options mCaptureOptions {};

    constexpr bool operator==(const Settings&) const noexcept = default;
  };

  WindowCaptureTab() = delete;
  static std::shared_ptr<WindowCaptureTab> Create(
    const audited_ptr<DXResources>&,
    KneeboardState*,
    const MatchSpecification&);
  static std::shared_ptr<WindowCaptureTab> Create(
    const audited_ptr<DXResources>&,
    KneeboardState*,
    const winrt::guid& persistentID,
    std::string_view title,
    const nlohmann::json& settings);
  virtual ~WindowCaptureTab();
  virtual std::string GetGlyph() const override;
  static std::string GetStaticGlyph();

  task<void> DisposeAsync() noexcept override;

  [[nodiscard]]
  virtual task<void> Reload() final override;
  virtual nlohmann::json GetSettings() const override;

  MatchSpecification GetMatchSpecification() const;
  task<void> SetMatchSpecification(const MatchSpecification&);

  bool IsInputEnabled() const;
  void SetIsInputEnabled(bool);

  using CaptureArea = HWNDPageSource::CaptureArea;
  CaptureArea GetCaptureArea() const;
  task<void> SetCaptureArea(CaptureArea);

  bool IsCursorCaptureEnabled() const;
  task<void> SetCursorCaptureEnabled(bool);

  static std::unordered_map<HWND, WindowSpecification> GetTopLevelWindows();
  static std::optional<WindowSpecification> GetWindowSpecification(HWND);

  virtual void PostCursorEvent(KneeboardViewID, const CursorEvent&, PageID)
    override final;

  void SendTextInput(std::string_view utf8Text);
  void SendKeyInput(uint16_t virtualKey, uint8_t modifiers);
  bool ToggleFocusForTyping();
  bool IsFocusForTypingActive() const noexcept;

  // **DO NOT** use OrderedEventQueue for this as it has a sleep
  fire_and_forget OnNewWindow(HWND hwnd);

 private:
  WindowCaptureTab(
    const audited_ptr<DXResources>&,
    KneeboardState*,
    const winrt::guid& persistentID,
    std::string_view title,
    const Settings&);
  VDXROVR::fire_and_forget TryToStartCapture();
  task<bool> TryToStartCapture(HWND hwnd);
  bool WindowMatches(HWND hwnd);

  VDXROVR::fire_and_forget OnWindowClosed();

  DisposalState mDisposal;

  winrt::apartment_context mUIThread;
  audited_ptr<DXResources> mDXR;
  KneeboardState* mKneeboard {nullptr};
  MatchSpecification mSpec;
  bool mSendInput = true;
  HWND mHwnd {};
  std::unordered_set<HWND> mPotentialHwnd;
  HWNDPageSource::Options mCaptureOptions {};
  std::shared_ptr<HWNDPageSource> mDelegate;

  wil::unique_hwineventhook mEventHook;
};

}// namespace VDXROVR
