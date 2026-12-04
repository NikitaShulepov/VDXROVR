// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#pragma once

#include <VDXROVR/DXResources.hpp>
#include <VDXROVR/Events.hpp>
#include <VDXROVR/IPageSource.hpp>
#include <VDXROVR/IPageSourceWithCursorEvents.hpp>
#include <VDXROVR/WGCRenderer.hpp>
#include <VDXROVR/WindowCaptureControl.hpp>

#include <VDXROVR/audited_ptr.hpp>
#include <VDXROVR/task.hpp>

#include <shims/winrt/base.h>

#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.System.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string_view>

#include <SetupAPI.h>

namespace VDXROVR {

class KneeboardState;

namespace D3D11 {
class SpriteBatch;
}

class HWNDPageSource final : public WGCRenderer,
                             public virtual IPageSourceWithCursorEvents,
                             public virtual EventReceiver {
 public:
  enum class CaptureArea {
    FullWindow,
    ClientArea,
  };
  struct Options : WGCRenderer::Options {
    CaptureArea mCaptureArea {CaptureArea::FullWindow};

    constexpr bool operator==(const Options&) const noexcept = default;
  };

  static task<std::shared_ptr<HWNDPageSource>> Create(
    audited_ptr<DXResources>,
    KneeboardState*,
    HWND window,
    Options options) noexcept;

  virtual ~HWNDPageSource();
  virtual task<void> DisposeAsync() noexcept override;

  bool HaveWindow() const;
  void InstallWindowHooks(HWND);

  virtual void PostCursorEvent(KneeboardViewID, const CursorEvent&, PageID)
    override final;
  void SendTextInput(std::string_view utf8Text);
  void SendKeyInput(uint16_t virtualKey, uint8_t modifiers);
  bool ToggleFocusForTyping();
  bool IsFocusForTypingActive() const noexcept;
  virtual bool CanClearUserInput() const override;
  virtual bool CanClearUserInput(PageID) const override;
  virtual void ClearUserInput(PageID) override;
  virtual void ClearUserInput() override;

  virtual PageIndex GetPageCount() const override;
  virtual std::vector<PageID> GetPageIDs() const override;
  virtual std::optional<PreferredSize> GetPreferredSize(PageID) override;
  task<void> RenderPage(RenderContext, PageID, PixelRect rect) override;

  Event<> evWindowClosedEvent;

  virtual std::optional<std::string> GetPersistentIDForPage(
    PageID) const override;
  virtual std::optional<PageID> GetPageIDFromPersistentID(
    std::string_view) const override;

 protected:
  virtual std::optional<float> GetHDRWhiteLevelInNits() const override;
  virtual winrt::Windows::Graphics::DirectX::DirectXPixelFormat GetPixelFormat()
    const override;
  virtual winrt::Windows::Graphics::Capture::GraphicsCaptureItem
  CreateWGCaptureItem() override;
  virtual PixelRect GetContentRect(const PixelSize& captureSize) const override;
  virtual PixelSize GetSwapchainDimensions(
    const PixelSize& captureSize) const override;

 private:
  using WGCRenderer::Render;
  HWNDPageSource() = delete;
  HWNDPageSource(
    const audited_ptr<DXResources>&,
    KneeboardState*,
    HWND window,
    const Options&);
  DisposalState mDisposal;
  [[nodiscard]]
  task<void> Init() noexcept;
  VDXROVR::fire_and_forget InitializeInputHook() noexcept;

  void LogAdapter(HMONITOR);
  void LogAdapter(HWND);

  const audited_ptr<DXResources> mDXR;

  winrt::apartment_context mUIThread;
  HWND mCaptureWindow {};
  HWND mInputWindow {};
  Options mOptions {};

  // In capture-space coordinates
  std::optional<PixelRect> GetClientArea(const PixelSize& captureSize) const;

  struct HookHandles {
    WindowCaptureControl::Handles mHooks64 {};
    winrt::handle mHook32Subprocess;
  };
  std::unordered_map<HWND, HookHandles> mHooks;

  bool HasActiveHookFor(HWND target) const;
  bool IsWindowFromCapturedProcess(HWND hwnd) const;
  bool IsPointOwnedByCapturedProcess(POINT screenPoint) const;
  bool BeginSeamlessInteraction(std::optional<POINT> verifyPoint);
  void EndSeamlessInteraction();
  VDXROVR::fire_and_forget ScheduleSeamlessReturn(
    uint64_t expectedGen,
    std::chrono::milliseconds delay);
  void DispatchSeamlessMouseInput(
    POINT screenPoint,
    uint32_t downButtons,
    uint32_t upButtons,
    int32_t wheelY,
    int32_t wheelX);
  void SendHardwareMouseFallback(
    POINT screenPoint,
    uint32_t downButtons,
    uint32_t upButtons,
    int32_t wheelY,
    int32_t wheelX);
  void SendHardwareTextFallback(std::wstring_view text);
  void SendHardwareKeyFallback(uint16_t virtualKey, uint8_t modifiers);

  uint32_t mMouseButtons {};
  HWND mLastTargetWindow {};
  POINT mLastLeftDownPoint {};
  std::chrono::steady_clock::time_point mLastLeftDownAt {};
  HWND mLastLeftDownWindow {};
  HWND mSavedForegroundWindow {};
  bool mFocusForTypingActive {false};
  bool mSeamlessSessionActive {false};
  uint64_t mSeamlessGen {0};
  bool mHasSavedCursorPos {false};
  POINT mSavedCursorPos {};
  std::chrono::steady_clock::time_point mLastInteractionAt {};
  POINT mPressAnchorScreenPoint {};
  std::chrono::steady_clock::time_point mPressAnchorAt {};
  bool mDragUnlocked {false};
  mutable size_t mRecreations = 0;

  FLOAT mSDRWhiteLevelInNits = D2D1_SCENE_REFERRED_SDR_WHITE_LEVEL;
  bool mIsHDR {false};
  winrt::Windows::Graphics::DirectX::DirectXPixelFormat mPixelFormat;

  PageID mPageID;
};

}// namespace VDXROVR
