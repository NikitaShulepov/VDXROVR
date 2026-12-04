// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include <VDXROVR/CursorEvent.hpp>
#include <VDXROVR/D3D11.hpp>
#include <VDXROVR/Filesystem.hpp>
#include <VDXROVR/HWNDPageSource.hpp>
#include <VDXROVR/KneeboardState.hpp>
#include <VDXROVR/RuntimeFiles.hpp>
#include <VDXROVR/WindowCaptureControl.hpp>

#include <VDXROVR/dprint.hpp>
#include <VDXROVR/scope_exit.hpp>

#include <shims/winrt/Microsoft.UI.Interop.h>

#include <libloaderapi.h>
#include <shellapi.h>

#include <winrt/Microsoft.Graphics.Display.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include <wil/cppwinrt.h>

#include <Windows.Graphics.Capture.Interop.h>
#include <Windows.Graphics.DirectX.Direct3D11.interop.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

#include <dwmapi.h>
#include <wow64apiset.h>

#include <wil/cppwinrt_helpers.h>

namespace WGC = winrt::Windows::Graphics::Capture;
namespace WGDX = winrt::Windows::Graphics::DirectX;

// TODO: error handling :)

namespace VDXROVR {

static UINT gControlMessage;

task<std::shared_ptr<HWNDPageSource>> HWNDPageSource::Create(
  audited_ptr<DXResources> dxr,
  KneeboardState* kneeboard,
  HWND window,
  Options options) noexcept {
  if (!gControlMessage) {
    gControlMessage =
      RegisterWindowMessageW(WindowCaptureControl::WindowMessageName);
    if (!gControlMessage) {
      dprint("Failed to Register a window message: {}", GetLastError());
    }
  }
  std::shared_ptr<HWNDPageSource> ret {
    new HWNDPageSource(dxr, kneeboard, window, options)};
  if (!ret->HaveWindow()) {
    co_return nullptr;
  }
  co_await ret->Init();
  co_return ret;
}

std::optional<float> HWNDPageSource::GetHDRWhiteLevelInNits() const {
  if (mIsHDR) {
    return mSDRWhiteLevelInNits;
  }
  return {};
}

winrt::Windows::Graphics::DirectX::DirectXPixelFormat
HWNDPageSource::GetPixelFormat() const {
  return mPixelFormat;
}

task<void> HWNDPageSource::Init() noexcept {
  co_await WGCRenderer::Init();
  co_return;
}

void HWNDPageSource::LogAdapter(HMONITOR monitor) {
  int adapterIndex = 0;
  winrt::com_ptr<IDXGIAdapter> adapter;
  while (mDXR->mDXGIFactory->EnumAdapters(adapterIndex++, adapter.put())
         == S_OK) {
    int outputIndex = 0;
    winrt::com_ptr<IDXGIOutput> output;
    while (adapter->EnumOutputs(outputIndex++, output.put()) == S_OK) {
      DXGI_OUTPUT_DESC outputDesc;
      output->GetDesc(&outputDesc);
      if (monitor == outputDesc.Monitor) {
        DXGI_ADAPTER_DESC adapterDesc;
        adapter->GetDesc(&adapterDesc);

        dprint(
          L"Capturing on monitor '{}' connected to adapter '{}' (LUID {:#x})",
          std::wstring_view {outputDesc.DeviceName},
          std::wstring_view {adapterDesc.Description},
          std::bit_cast<uint64_t>(adapterDesc.AdapterLuid));

        if (
          std::bit_cast<uint64_t>(adapterDesc.AdapterLuid)
          != mDXR->mAdapterLUID) {
          dprint.Warning(
            "Capture adapter LUID {:#x} != VDXROVR adapter LUID {:#x}",
            std::bit_cast<uint64_t>(adapterDesc.AdapterLuid),
            mDXR->mAdapterLUID);
        }
        return;
      }
      output = nullptr;
    }
    adapter = nullptr;
  }
}

void HWNDPageSource::LogAdapter(HWND window) {
  auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
  LogAdapter(monitor);
}

winrt::Windows::Graphics::Capture::GraphicsCaptureItem
HWNDPageSource::CreateWGCaptureItem() {
  WGC::GraphicsCaptureItem item {nullptr};
  auto wgiFactory = winrt::get_activation_factory<WGC::GraphicsCaptureItem>();
  auto interopFactory = wgiFactory.as<IGraphicsCaptureItemInterop>();
  try {
    winrt::check_hresult(interopFactory->CreateForWindow(
      mCaptureWindow,
      winrt::guid_of<WGC::GraphicsCaptureItem>(),
      winrt::put_abi(item)));
    LogAdapter(mCaptureWindow);
  } catch (const winrt::hresult_error& e) {
    dprint(
      "Error initializing Windows::Graphics::Capture::GraphicsCaptureItem "
      "for window: "
      "{} ({})",
      winrt::to_string(e.message()),
      static_cast<int64_t>(e.code().value));

    // We can't capture full-screen windows; if that's the problem, capture
    // the full screen instead :)
    RECT windowRect;
    if (!GetWindowRect(mCaptureWindow, &windowRect)) {
      dprint("Failed to get window rect");
      return nullptr;
    }
    const auto monitor =
      MonitorFromWindow(mCaptureWindow, MONITOR_DEFAULTTONULL);
    MONITORINFOEXW monitorInfo {sizeof(MONITORINFOEXW)};
    if (!GetMonitorInfoW(monitor, &monitorInfo)) {
      dprint("Failed to get monitor info");
      return nullptr;
    }
    if (windowRect != monitorInfo.rcMonitor) {
      return nullptr;
    }

    try {
      winrt::check_hresult(interopFactory->CreateForMonitor(
        monitor,
        winrt::guid_of<WGC::GraphicsCaptureItem>(),
        winrt::put_abi(item)));
      LogAdapter(monitor);
    } catch (const winrt::hresult_error& e) {
      dprint(
        "Error initializing Windows::Graphics::Capture::GraphicsCaptureItem "
        "for monitor: "
        "{} ({})",
        winrt::to_string(e.message()),
        static_cast<int64_t>(e.code().value));
      return nullptr;
    }
  }

  {
    // DisplayInformation::CreateForWindowId only works for windows owned by
    // this thread (and process)... so we'll jump through some hoops.
    const auto monitor =
      MonitorFromWindow(mCaptureWindow, MONITOR_DEFAULTTONULL);
    auto displayID = winrt::Microsoft::UI::GetDisplayIdFromMonitor(monitor);
    auto di = winrt::Microsoft::Graphics::Display::DisplayInformation::
      CreateForDisplayId(displayID);
    auto aci = di.GetAdvancedColorInfo();
    // WideColorGamut and HighDynamicRange are distinct options here, but
    // I think they can both be treated the same; for non-HDR displays,
    // ACI reports standard white level, and for everything except SDR
    // we *should* have the color luminance points
    mIsHDR = aci.CurrentAdvancedColorKind()
      != winrt::Microsoft::Graphics::Display::DisplayAdvancedColorKind::
        StandardDynamicRange;

    if (mIsHDR) {
      mPixelFormat = WGDX::DirectXPixelFormat::R16G16B16A16Float;
      mSDRWhiteLevelInNits = static_cast<FLOAT>(aci.SdrWhiteLevelInNits());
    } else {
      mPixelFormat = WGDX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
      mSDRWhiteLevelInNits = D2D1_SCENE_REFERRED_SDR_WHITE_LEVEL;
    }
  }

  item.Closed([this](auto&, auto&) {
    this->mCaptureWindow = {};
    this->mInputWindow = {};
    this->evWindowClosedEvent.Emit();
  });
  this->InitializeInputHook();
  return item;
}

VDXROVR::fire_and_forget HWNDPageSource::InitializeInputHook() noexcept {
  auto weak = weak_from_this();
  auto uiThread = mUIThread;
  co_await winrt::resume_after(std::chrono::milliseconds(100));
  auto self = weak.lock();
  if (!self) {
    co_return;
  }
  co_await uiThread;
  if (!mCaptureWindow || !IsWindow(mCaptureWindow)) {
    co_return;
  }
  InstallWindowHooks(mCaptureWindow);
  if (mInputWindow && mInputWindow != mCaptureWindow) {
    InstallWindowHooks(mInputWindow);
  }
  PostMessageW(
    mCaptureWindow,
    gControlMessage,
    static_cast<WPARAM>(WindowCaptureControl::WParam::Initialize),
    reinterpret_cast<LPARAM>(mCaptureWindow));
}

HWNDPageSource::HWNDPageSource(
  const audited_ptr<DXResources>& dxr,
  KneeboardState* kneeboard,
  HWND window,
  const Options& options)
  : WGCRenderer(dxr, kneeboard, options),
    mDXR(dxr),
    mCaptureWindow(window),
    mOptions(options) {
  this->AddEventListener(
    WGCRenderer::evNeedsRepaintEvent, IPageSource::evNeedsRepaintEvent);
  // Handle UWP input
  if (
    HWND child =
      FindWindowExW(window, {}, L"ApplicationFrameInputSinkWindow", nullptr)) {
    mInputWindow = child;
  } else {
    mInputWindow = window;
  }
}

bool HWNDPageSource::HaveWindow() const {
  return static_cast<bool>(mCaptureWindow);
}

HWNDPageSource::~HWNDPageSource() = default;

task<void> HWNDPageSource::DisposeAsync() noexcept {
  IPageSource::mThreadGuard.CheckThread();

  const auto disposing = co_await mDisposal.StartOnce();
  if (!disposing) {
    co_return;
  }

  auto self = shared_from_this();
  auto thread = mUIThread;

  this->RemoveAllEventListeners();
  mFocusForTypingActive = false;
  this->EndSeamlessInteraction();
  if (mSavedForegroundWindow && IsWindow(mSavedForegroundWindow)) {
    SetForegroundWindow(mSavedForegroundWindow);
  }
  mSavedForegroundWindow = {};
  for (auto& [hwnd, handles]: mHooks) {
    if (handles.mHook32Subprocess) {
      TerminateProcess(handles.mHook32Subprocess.get(), 0);
      handles.mHook32Subprocess = {};
    }
  }

  co_await WGCRenderer::DisposeAsync();
  co_await thread;
}

PixelRect HWNDPageSource::GetContentRect(const PixelSize& captureSize) const {
  if (mOptions.mCaptureArea != CaptureArea::ClientArea) {
    if (mOptions.mCaptureArea != CaptureArea::FullWindow) {
      dprint("Invalid capture area specified, defaulting to full window");
      VDXROVR_BREAK;
    }
    return {{0, 0}, captureSize};
  }

  // Client area requested
  const auto clientArea = this->GetClientArea(captureSize);
  if (!clientArea) {
    return {{0, 0}, captureSize};
  }

  return *clientArea;
}

PixelSize HWNDPageSource::GetSwapchainDimensions(
  const PixelSize& contentSize) const {
  // Don't create massive buffers if it just moves between a few fixed
  // sizes, but create full-screen buffers for smoothness if it's being
  // resized a bunch
  if (++mRecreations <= 10) {
    return contentSize;
  }
  const auto monitor = MonitorFromWindow(mCaptureWindow, MONITOR_DEFAULTTONULL);
  if (!monitor) {
    return contentSize;
  }

  MONITORINFO info {sizeof(MONITORINFO)};
  if (!GetMonitorInfoW(monitor, &info)) {
    return contentSize;
  }
  const auto monitorWidth =
    static_cast<uint32_t>(info.rcMonitor.right - info.rcMonitor.left);
  const auto monitorHeight =
    static_cast<uint32_t>(info.rcMonitor.bottom - info.rcMonitor.top);
  dprint(L"Window capture monitor is {}x{}", monitorWidth, monitorHeight);
  return {
    std::max(contentSize.mWidth, monitorWidth),
    std::max(contentSize.mHeight, monitorHeight),
  };
}

namespace {

LRESULT SafeSendMessage(
  HWND hwnd,
  UINT msg,
  WPARAM wParam,
  LPARAM lParam,
  UINT timeoutMs = 50) {
  DWORD_PTR result = 0;
  if (!SendMessageTimeoutW(
        hwnd,
        msg,
        wParam,
        lParam,
        SMTO_ABORTIFHUNG | SMTO_NORMAL,
        timeoutMs,
        &result)) {
    return 0;
  }
  return static_cast<LRESULT>(result);
}

std::optional<POINT> MapCursorToScreenPoint(
  HWND captureWindow,
  HWNDPageSource::CaptureArea captureArea,
  const PixelSize& contentSize,
  float evX,
  float evY) {
  if (!captureWindow || !IsWindow(captureWindow) || IsIconic(captureWindow)) {
    return std::nullopt;
  }

  RECT screenRect {};
  if (captureArea == HWNDPageSource::CaptureArea::ClientArea) {
    RECT clientRect {};
    if (!GetClientRect(captureWindow, &clientRect)) {
      return std::nullopt;
    }
    POINT origin {0, 0};
    if (!ClientToScreen(captureWindow, &origin)) {
      return std::nullopt;
    }
    screenRect.left = origin.x + clientRect.left;
    screenRect.top = origin.y + clientRect.top;
    screenRect.right = origin.x + clientRect.right;
    screenRect.bottom = origin.y + clientRect.bottom;
  } else {
    if (
      DwmGetWindowAttribute(
        captureWindow,
        DWMWA_EXTENDED_FRAME_BOUNDS,
        &screenRect,
        sizeof(screenRect))
      != S_OK) {
      if (!GetWindowRect(captureWindow, &screenRect)) {
        return std::nullopt;
      }
    }
  }

  const LONG rectW = screenRect.right - screenRect.left;
  const LONG rectH = screenRect.bottom - screenRect.top;
  if (rectW <= 0 || rectH <= 0) {
    return std::nullopt;
  }

  const float contentW =
    contentSize.mWidth > 0 ? static_cast<float>(contentSize.mWidth) : static_cast<float>(rectW);
  const float contentH =
    contentSize.mHeight > 0 ? static_cast<float>(contentSize.mHeight) : static_cast<float>(rectH);

  const float u = std::clamp(evX / (std::max)(1.0f, contentW), 0.0f, 1.0f);
  const float v = std::clamp(evY / (std::max)(1.0f, contentH), 0.0f, 1.0f);

  const LONG x = std::clamp(
    screenRect.left + static_cast<LONG>(std::lround(u * static_cast<float>(rectW - 1))),
    screenRect.left,
    screenRect.right - 1);
  const LONG y = std::clamp(
    screenRect.top + static_cast<LONG>(std::lround(v * static_cast<float>(rectH - 1))),
    screenRect.top,
    screenRect.bottom - 1);
  return POINT {x, y};
}

struct PopupSearchState {
  HWND mCaptureWindow {};
  DWORD mProcessId {};
  POINT mScreenPoint {};
  HWND mFound {};
};

BOOL CALLBACK EnumPopupWindowProc(HWND hwnd, LPARAM lParam) {
  auto* state = reinterpret_cast<PopupSearchState*>(lParam);
  if (hwnd == state->mCaptureWindow) {
    // Reached the captured window in Z-order; nothing below it can cover it.
    return FALSE;
  }
  if (!IsWindowVisible(hwnd)) {
    return TRUE;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid != state->mProcessId) {
    return TRUE;
  }
  const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (exStyle & WS_EX_TRANSPARENT) {
    return TRUE;
  }
  const bool ownedByCapture =
    GetWindow(hwnd, GW_OWNER) == state->mCaptureWindow
    || GetAncestor(hwnd, GA_ROOTOWNER) == state->mCaptureWindow;
  const bool isPopup = (style & WS_POPUP) != 0;
  if (!ownedByCapture && !isPopup) {
    return TRUE;
  }
  RECT r {};
  if (!GetWindowRect(hwnd, &r) || !PtInRect(&r, state->mScreenPoint)) {
    return TRUE;
  }
  state->mFound = hwnd;
  return FALSE;
}

HWND FindSameProcessPopupAtPoint(HWND captureWindow, POINT screenPoint) {
  DWORD pid = 0;
  GetWindowThreadProcessId(captureWindow, &pid);
  if (!pid) {
    return nullptr;
  }
  PopupSearchState state {
    .mCaptureWindow = captureWindow,
    .mProcessId = pid,
    .mScreenPoint = screenPoint,
    .mFound = nullptr,
  };
  EnumWindows(&EnumPopupWindowProc, reinterpret_cast<LPARAM>(&state));
  return state.mFound;
}

std::tuple<HWND, POINT> ResolveWindowAndPoint(
  HWND rootWindow,
  POINT screenPoint) {
  HWND current = rootWindow;
  POINT clientPoint = screenPoint;
  for (int depth = 0; depth < 32; ++depth) {
    clientPoint = screenPoint;
    ScreenToClient(current, &clientPoint);
    const auto child = ChildWindowFromPointEx(
      current,
      clientPoint,
      CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
    if (!child || child == current) {
      break;
    }
    current = child;
  }
  clientPoint = screenPoint;
  ScreenToClient(current, &clientPoint);
  return {current, clientPoint};
}

void BringWindowToForegroundRobust(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd)) {
    return;
  }
  if (IsIconic(hwnd)) {
    ShowWindowAsync(hwnd, SW_RESTORE);
  }
  if (GetForegroundWindow() == hwnd) {
    return;
  }
  // Never call AttachThreadInput from our UI thread to an external VR game or
  // captured app thread: linking Win32 input queues can deadlock our UI frame
  // loop (freezing WGC capture and blocking clean app shutdown).
  AllowSetForegroundWindow(ASFW_ANY);
  SetWindowPos(
    hwnd,
    HWND_TOP,
    0,
    0,
    0,
    0,
    SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
  SetForegroundWindow(hwnd);
}

void ScreenPointToAbsoluteMouse(POINT screenPoint, LONG& outX, LONG& outY) {
  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = (std::max)(2, GetSystemMetrics(SM_CXVIRTUALSCREEN));
  const int vh = (std::max)(2, GetSystemMetrics(SM_CYVIRTUALSCREEN));
  outX = static_cast<LONG>(
    std::lround((static_cast<double>(screenPoint.x - vx) * 65535.0) / static_cast<double>(vw - 1)));
  outY = static_cast<LONG>(
    std::lround((static_cast<double>(screenPoint.y - vy) * 65535.0) / static_cast<double>(vh - 1)));
}

}// namespace

bool HWNDPageSource::HasActiveHookFor(HWND target) const {
  const auto check = [&](HWND h) {
    if (!h) {
      return false;
    }
    const auto it = mHooks.find(h);
    if (it == mHooks.end()) {
      return false;
    }
    return it->second.mHooks64.IsValid() || static_cast<bool>(it->second.mHook32Subprocess);
  };
  return check(target) || check(mCaptureWindow) || check(mInputWindow);
}

bool HWNDPageSource::IsWindowFromCapturedProcess(HWND hwnd) const {
  if (!hwnd || !mCaptureWindow || !IsWindow(hwnd) || !IsWindow(mCaptureWindow)) {
    return false;
  }
  if (hwnd == mCaptureWindow || hwnd == mInputWindow) {
    return true;
  }
  if (
    GetAncestor(hwnd, GA_ROOT) == mCaptureWindow
    || GetAncestor(hwnd, GA_ROOTOWNER) == mCaptureWindow
    || GetWindow(hwnd, GW_OWNER) == mCaptureWindow) {
    return true;
  }
  DWORD capturePid = 0;
  DWORD targetPid = 0;
  GetWindowThreadProcessId(mCaptureWindow, &capturePid);
  GetWindowThreadProcessId(hwnd, &targetPid);
  return capturePid != 0 && capturePid == targetPid;
}

bool HWNDPageSource::IsPointOwnedByCapturedProcess(POINT screenPoint) const {
  if (!mCaptureWindow || !IsWindow(mCaptureWindow) || IsIconic(mCaptureWindow)) {
    return false;
  }
  const HWND hit = WindowFromPoint(screenPoint);
  if (!hit) {
    return false;
  }
  return this->IsWindowFromCapturedProcess(hit);
}

bool HWNDPageSource::BeginSeamlessInteraction(std::optional<POINT> verifyPoint) {
  if (!mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return false;
  }
  if (!mSeamlessSessionActive) {
    POINT cur {};
    if (GetCursorPos(&cur) != FALSE) {
      mSavedCursorPos = cur;
      mHasSavedCursorPos = true;
    }
    const HWND fg = GetForegroundWindow();
    if (fg && !this->IsWindowFromCapturedProcess(fg)) {
      mSavedForegroundWindow = fg;
    }
    mSeamlessSessionActive = true;
  }
  ++mSeamlessGen;
  mLastInteractionAt = std::chrono::steady_clock::now();

  if (IsIconic(mCaptureWindow)) {
    ShowWindowAsync(mCaptureWindow, SW_RESTORE);
  }
  const HWND curFg = GetForegroundWindow();
  if (!this->IsWindowFromCapturedProcess(curFg)) {
    BringWindowToForegroundRobust(mCaptureWindow);
  }

  if (verifyPoint && !this->IsPointOwnedByCapturedProcess(*verifyPoint)) {
    SetWindowPos(
      mCaptureWindow,
      HWND_TOP,
      0,
      0,
      0,
      0,
      SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
    BringWindowToForegroundRobust(mCaptureWindow);
  }

  return !verifyPoint || this->IsPointOwnedByCapturedProcess(*verifyPoint);
}

void HWNDPageSource::EndSeamlessInteraction() {
  if (!mSeamlessSessionActive) {
    return;
  }
  mSeamlessSessionActive = false;
  ++mSeamlessGen;
  if (mHasSavedCursorPos) {
    SetCursorPos(mSavedCursorPos.x, mSavedCursorPos.y);
    mHasSavedCursorPos = false;
  }
  if (
    !mFocusForTypingActive && mSavedForegroundWindow
    && IsWindow(mSavedForegroundWindow)) {
    BringWindowToForegroundRobust(mSavedForegroundWindow);
    mSavedForegroundWindow = {};
  }
}

VDXROVR::fire_and_forget HWNDPageSource::ScheduleSeamlessReturn(
  uint64_t expectedGen,
  std::chrono::milliseconds delay) {
  auto weak = weak_from_this();
  auto uiThread = mUIThread;
  co_await winrt::resume_after(delay);
  auto self = weak.lock();
  if (!self) {
    co_return;
  }
  co_await uiThread;
  if (
    mSeamlessSessionActive && mSeamlessGen == expectedGen
    && mMouseButtons == 0 && !mFocusForTypingActive) {
    this->EndSeamlessInteraction();
  }
}

void HWNDPageSource::DispatchSeamlessMouseInput(
  POINT screenPoint,
  uint32_t downButtons,
  uint32_t upButtons,
  int32_t wheelY,
  int32_t wheelX) {
  // Clear any lingering WindowCaptureHook spoof state before firing real OS
  // SendInput so GetKeyState(VK_LBUTTON) and GetCursorPos are never overridden.
  if (mCaptureWindow && IsWindow(mCaptureWindow)) {
    PostMessageW(
      mCaptureWindow,
      gControlMessage,
      static_cast<WPARAM>(WindowCaptureControl::WParam::EndInjection),
      1);
  }
  if (mInputWindow && mInputWindow != mCaptureWindow && IsWindow(mInputWindow)) {
    PostMessageW(
      mInputWindow,
      gControlMessage,
      static_cast<WPARAM>(WindowCaptureControl::WParam::EndInjection),
      1);
  }

  LONG absX = 0;
  LONG absY = 0;
  ScreenPointToAbsoluteMouse(screenPoint, absX, absY);

  std::vector<INPUT> inputs;
  inputs.reserve(8);
  {
    INPUT move {};
    move.type = INPUT_MOUSE;
    move.mi.dx = absX;
    move.mi.dy = absY;
    move.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    inputs.push_back(move);
  }

  auto pushBtn = [&](DWORD flag) {
    INPUT ev {};
    ev.type = INPUT_MOUSE;
    ev.mi.dwFlags = flag;
    inputs.push_back(ev);
  };
  if (downButtons & 1u) {
    pushBtn(MOUSEEVENTF_LEFTDOWN);
  }
  if (upButtons & 1u) {
    pushBtn(MOUSEEVENTF_LEFTUP);
  }
  if (downButtons & 2u) {
    pushBtn(MOUSEEVENTF_RIGHTDOWN);
  }
  if (upButtons & 2u) {
    pushBtn(MOUSEEVENTF_RIGHTUP);
  }
  if (downButtons & 4u) {
    pushBtn(MOUSEEVENTF_MIDDLEDOWN);
  }
  if (upButtons & 4u) {
    pushBtn(MOUSEEVENTF_MIDDLEUP);
  }
  if (wheelY != 0) {
    INPUT ev {};
    ev.type = INPUT_MOUSE;
    ev.mi.dwFlags = MOUSEEVENTF_WHEEL;
    ev.mi.mouseData = static_cast<DWORD>(wheelY);
    inputs.push_back(ev);
  }
  if (wheelX != 0) {
    INPUT ev {};
    ev.type = INPUT_MOUSE;
    ev.mi.dwFlags = MOUSEEVENTF_HWHEEL;
    ev.mi.mouseData = static_cast<DWORD>(wheelX);
    inputs.push_back(ev);
  }

  if (!inputs.empty()) {
    SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  }
}

void HWNDPageSource::SendHardwareMouseFallback(
  POINT screenPoint,
  uint32_t downButtons,
  uint32_t upButtons,
  int32_t wheelY,
  int32_t wheelX) {
  if (!this->BeginSeamlessInteraction(screenPoint)) {
    return;
  }
  this->DispatchSeamlessMouseInput(screenPoint, downButtons, upButtons, wheelY, wheelX);
  if (mMouseButtons == 0 && !mFocusForTypingActive) {
    this->ScheduleSeamlessReturn(mSeamlessGen, std::chrono::milliseconds(450));
  }
}

void HWNDPageSource::SendHardwareTextFallback(std::wstring_view text) {
  if (text.empty() || !mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return;
  }
  this->BeginSeamlessInteraction(std::nullopt);

  std::vector<INPUT> inputs;
  inputs.reserve(text.size() * 2);
  for (wchar_t ch: text) {
    INPUT down {};
    down.type = INPUT_KEYBOARD;
    down.ki.wScan = static_cast<WORD>(ch);
    down.ki.dwFlags = KEYEVENTF_UNICODE;
    inputs.push_back(down);

    INPUT up = down;
    up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    inputs.push_back(up);
  }
  if (!inputs.empty()) {
    SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  }

  if (!mFocusForTypingActive) {
    this->ScheduleSeamlessReturn(mSeamlessGen, std::chrono::milliseconds(1200));
  }
}

void HWNDPageSource::SendHardwareKeyFallback(
  uint16_t virtualKey,
  uint8_t modifiers) {
  if (!virtualKey || !mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return;
  }
  this->BeginSeamlessInteraction(std::nullopt);

  std::vector<INPUT> inputs;
  auto pushVk = [&](WORD vk, bool keyUp) {
    INPUT ev {};
    ev.type = INPUT_KEYBOARD;
    ev.ki.wVk = vk;
    ev.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    ev.ki.dwFlags = keyUp ? KEYEVENTF_KEYUP : 0;
    if (
      vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN
      || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT
      || vk == VK_INSERT || vk == VK_DELETE) {
      ev.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    inputs.push_back(ev);
  };

  if (modifiers & 2u) {
    pushVk(VK_CONTROL, false);
  }
  if (modifiers & 4u) {
    pushVk(VK_MENU, false);
  }
  if (modifiers & 1u) {
    pushVk(VK_SHIFT, false);
  }
  pushVk(static_cast<WORD>(virtualKey), false);
  pushVk(static_cast<WORD>(virtualKey), true);
  if (modifiers & 1u) {
    pushVk(VK_SHIFT, true);
  }
  if (modifiers & 4u) {
    pushVk(VK_MENU, true);
  }
  if (modifiers & 2u) {
    pushVk(VK_CONTROL, true);
  }

  if (!inputs.empty()) {
    SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  }

  if (!mFocusForTypingActive) {
    this->ScheduleSeamlessReturn(mSeamlessGen, std::chrono::milliseconds(1200));
  }
}

void HWNDPageSource::SendTextInput(std::string_view utf8Text) {
  if (utf8Text.empty() || !mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return;
  }
  const int wideLen = MultiByteToWideChar(
    CP_UTF8, 0, utf8Text.data(), static_cast<int>(utf8Text.size()), nullptr, 0);
  if (wideLen <= 0) {
    return;
  }
  std::wstring wide(static_cast<size_t>(wideLen), L'\0');
  MultiByteToWideChar(
    CP_UTF8,
    0,
    utf8Text.data(),
    static_cast<int>(utf8Text.size()),
    wide.data(),
    wideLen);

  // Seamless direct Unicode SendInput works identically to BrowserTab across
  // Chrome, Discord, Telegram, Electron, UWP, WinUI3, and classic Win32 apps
  // without requiring the user to toggle Focus manually.
  this->SendHardwareTextFallback(wide);
}

void HWNDPageSource::SendKeyInput(uint16_t virtualKey, uint8_t modifiers) {
  if (!virtualKey || !mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return;
  }
  this->SendHardwareKeyFallback(virtualKey, modifiers);
}

bool HWNDPageSource::ToggleFocusForTyping() {
  if (!mCaptureWindow || !IsWindow(mCaptureWindow)) {
    mFocusForTypingActive = false;
    return false;
  }
  if (!mFocusForTypingActive) {
    const HWND fg = GetForegroundWindow();
    if (fg && !this->IsWindowFromCapturedProcess(fg)) {
      mSavedForegroundWindow = fg;
    }
    BringWindowToForegroundRobust(mCaptureWindow);
    mFocusForTypingActive = true;
    return true;
  }
  mFocusForTypingActive = false;
  if (mSeamlessSessionActive) {
    this->EndSeamlessInteraction();
  } else if (mSavedForegroundWindow && IsWindow(mSavedForegroundWindow)) {
    BringWindowToForegroundRobust(mSavedForegroundWindow);
    mSavedForegroundWindow = {};
  }
  return false;
}

bool HWNDPageSource::IsFocusForTypingActive() const noexcept {
  return mFocusForTypingActive;
}

void HWNDPageSource::PostCursorEvent(
  KneeboardViewID,
  const CursorEvent& ev,
  PageID pageID) {
  if (!mCaptureWindow || !IsWindow(mCaptureWindow)) {
    return;
  }

  if (ev.mTouchState == CursorTouchState::NotNearSurface) {
    const uint32_t held = mMouseButtons;
    mMouseButtons = {};
    mDragUnlocked = false;
    if (mSeamlessSessionActive) {
      if (held != 0) {
        POINT cur {};
        GetCursorPos(&cur);
        this->DispatchSeamlessMouseInput(cur, 0u, held, 0, 0);
      }
      this->EndSeamlessInteraction();
    } else if (mLastTargetWindow && IsWindow(mLastTargetWindow)) {
      if (held & 1u) {
        PostMessageW(mLastTargetWindow, WM_LBUTTONUP, 0, 0);
      }
      if (held & 2u) {
        PostMessageW(mLastTargetWindow, WM_RBUTTONUP, 0, 0);
      }
      if (held & 4u) {
        PostMessageW(mLastTargetWindow, WM_MBUTTONUP, 0, 0);
      }
      PostMessageW(mLastTargetWindow, WM_MOUSELEAVE, 0, 0);
    }
    return;
  }

  // Wake minimized captured window automatically on click, just like a web tab.
  if (IsIconic(mCaptureWindow)) {
    if (ev.mButtons != 0) {
      ShowWindowAsync(mCaptureWindow, SW_RESTORE);
    }
    return;
  }

  const auto prefSize = this->GetPreferredSize(pageID);
  const PixelSize contentSize = prefSize ? prefSize->mPixelSize : PixelSize {};
  const auto mappedScreenPt = MapCursorToScreenPoint(
    mCaptureWindow, mOptions.mCaptureArea, contentSize, ev.mX, ev.mY);
  if (!mappedScreenPt) {
    return;
  }
  POINT screenPoint = *mappedScreenPt;

  constexpr uint32_t kButtonMask = 1u | 2u | 4u;
  const uint32_t buttons = ev.mButtons & kButtonMask;
  const uint32_t down = (buttons & ~mMouseButtons);
  const uint32_t up = (mMouseButtons & ~buttons);
  mMouseButtons = buttons;

  // Click-stabilization deadzone: pin small VR hand tremor during a quick
  // trigger squeeze to the exact press pixel so clicks and double-clicks never
  // turn into accidental drags, while unlocking immediately for real drags.
  const auto now = std::chrono::steady_clock::now();
  if (down & 1u) {
    mPressAnchorScreenPoint = screenPoint;
    mPressAnchorAt = now;
    mDragUnlocked = false;
  } else if ((buttons & 1u) || (up & 1u)) {
    if (!mDragUnlocked) {
      const int dragDeadzone =
        (std::max)(10, (std::max)(GetSystemMetrics(SM_CXDRAG), GetSystemMetrics(SM_CYDRAG)) * 2);
      const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - mPressAnchorAt).count();
      if (
        std::abs(screenPoint.x - mPressAnchorScreenPoint.x) >= dragDeadzone
        || std::abs(screenPoint.y - mPressAnchorScreenPoint.y) >= dragDeadzone
        || elapsedMs >= 220) {
        mDragUnlocked = true;
      } else {
        screenPoint = mPressAnchorScreenPoint;
      }
    }
  }
  if ((buttons & 1u) == 0) {
    mDragUnlocked = false;
  }

  const bool hasAction =
    (down != 0) || (up != 0) || (ev.mWheelDeltaY != 0) || (ev.mWheelDeltaX != 0);

  // Seamless web-like direct OS input on click, drag, or wheel:
  // brings the captured window up, verifies WindowFromPoint belongs to the
  // captured process (so it can never accidentally click the VR game), and
  // dispatches real OS SendInput so Chrome, Discord, Electron, Steam, Spotify,
  // UWP, WinUI3, menus, sliders, and scrollbars all respond on the 1st try!
  if (hasAction || buttons != 0) {
    if (this->BeginSeamlessInteraction(screenPoint)) {
      this->DispatchSeamlessMouseInput(
        screenPoint, down, up, ev.mWheelDeltaY, ev.mWheelDeltaX);
      if (buttons == 0 && !mFocusForTypingActive) {
        this->ScheduleSeamlessReturn(mSeamlessGen, std::chrono::milliseconds(450));
      }
      return;
    }
  } else if (mSeamlessSessionActive) {
    const auto idleMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(now - mLastInteractionAt).count();
    if (!mFocusForTypingActive && idleMs >= 450) {
      this->EndSeamlessInteraction();
    } else if (this->IsPointOwnedByCapturedProcess(screenPoint)) {
      // Keep open dropdowns/hover tooltips alive smoothly during active burst.
      this->DispatchSeamlessMouseInput(screenPoint, 0u, 0u, 0, 0);
      return;
    }
  }

  // Background hover (or exclusive-topmost fallback when SendInput cannot see
  // the captured window): route cleanly via hooks without stealing game focus.
  HWND rootTarget = FindSameProcessPopupAtPoint(mCaptureWindow, screenPoint);
  if (!rootTarget) {
    rootTarget = mInputWindow ? mInputWindow : mCaptureWindow;
  }
  const auto [target, point] = ResolveWindowAndPoint(rootTarget, screenPoint);
  if (!target || !IsWindow(target)) {
    return;
  }

  InstallWindowHooks(target);
  if (mCaptureWindow != target) {
    InstallWindowHooks(mCaptureWindow);
  }
  mLastTargetWindow = target;

  WPARAM wParam {};
  if (buttons & 1u) {
    wParam |= MK_LBUTTON;
  }
  if (buttons & 2u) {
    wParam |= MK_RBUTTON;
  }
  if (buttons & 4u) {
    wParam |= MK_MBUTTON;
  }
  const LPARAM clientLParam = MAKELPARAM(point.x, point.y);
  const LPARAM screenLParam = MAKELPARAM(screenPoint.x, screenPoint.y);

  // Background hover uses lightweight non-blocking PostMessageW so it never
  // stalls the UI thread or steals focus from the VR game.
  if (!hasAction && buttons == 0) {
    if (this->HasActiveHookFor(target)) {
      PostMessageW(
        target,
        gControlMessage,
        static_cast<WPARAM>(WindowCaptureControl::WParam::StartInjection),
        reinterpret_cast<LPARAM>(mCaptureWindow));
      PostMessageW(target, WM_MOUSEMOVE, wParam, clientLParam);
      PostMessageW(
        target,
        gControlMessage,
        static_cast<WPARAM>(WindowCaptureControl::WParam::EndInjection),
        0);
    }
    return;
  }

  if (!this->HasActiveHookFor(target)) {
    return;
  }

  SafeSendMessage(
    target,
    gControlMessage,
    static_cast<WPARAM>(WindowCaptureControl::WParam::StartInjection),
    reinterpret_cast<LPARAM>(mCaptureWindow));
  const scope_exit unhook([=]() {
    SafeSendMessage(
      target,
      gControlMessage,
      static_cast<WPARAM>(WindowCaptureControl::WParam::EndInjection),
      0);
  });

  LRESULT hitTest = HTCLIENT;
  if (mOptions.mCaptureArea == CaptureArea::FullWindow && target == mCaptureWindow) {
    hitTest = SafeSendMessage(target, WM_NCHITTEST, 0, screenLParam);
    if (hitTest == HTNOWHERE || hitTest == HTERROR || hitTest == HTTRANSPARENT) {
      hitTest = HTCLIENT;
    }
  }
  const bool isNonClient = (hitTest != HTCLIENT);

  if (isNonClient) {
    SafeSendMessage(
      target,
      WM_SETCURSOR,
      reinterpret_cast<WPARAM>(target),
      MAKELPARAM(hitTest, WM_NCMOUSEMOVE));
    SafeSendMessage(target, WM_NCMOUSEMOVE, static_cast<WPARAM>(hitTest), screenLParam);
  } else {
    SafeSendMessage(
      target,
      WM_SETCURSOR,
      reinterpret_cast<WPARAM>(target),
      MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    SafeSendMessage(target, WM_MOUSEMOVE, wParam, clientLParam);
  }

  if (ev.mWheelDeltaY != 0) {
    SafeSendMessage(
      target,
      WM_MOUSEWHEEL,
      MAKEWPARAM(
        static_cast<uint16_t>(wParam),
        static_cast<uint16_t>(ev.mWheelDeltaY)),
      screenLParam);
  }
  if (ev.mWheelDeltaX != 0) {
    SafeSendMessage(
      target,
      WM_MOUSEHWHEEL,
      MAKEWPARAM(
        static_cast<uint16_t>(wParam),
        static_cast<uint16_t>(ev.mWheelDeltaX)),
      screenLParam);
  }

  if (down == 0 && up == 0) {
    return;
  }

  if (down != 0) {
    const UINT activatingMsg = (down & 1u)
      ? (isNonClient ? WM_NCLBUTTONDOWN : WM_LBUTTONDOWN)
      : (down & 2u)
        ? (isNonClient ? WM_NCRBUTTONDOWN : WM_RBUTTONDOWN)
        : (isNonClient ? WM_NCMBUTTONDOWN : WM_MBUTTONDOWN);
    SafeSendMessage(
      target,
      WM_MOUSEACTIVATE,
      reinterpret_cast<WPARAM>(mCaptureWindow),
      MAKELPARAM(hitTest, activatingMsg));
    SafeSendMessage(mCaptureWindow, WM_ACTIVATE, WA_CLICKACTIVE, 0);
  }

  if (down & 1u) {
    const auto maxDt = std::chrono::milliseconds(GetDoubleClickTime());
    const int halfW = (std::max)(2, GetSystemMetrics(SM_CXDOUBLECLK) / 2);
    const int halfH = (std::max)(2, GetSystemMetrics(SM_CYDOUBLECLK) / 2);
    const bool isDblClick = (mLastLeftDownWindow == target)
      && (mLastLeftDownAt.time_since_epoch().count() != 0)
      && ((now - mLastLeftDownAt) <= maxDt)
      && (std::abs(screenPoint.x - mLastLeftDownPoint.x) <= halfW)
      && (std::abs(screenPoint.y - mLastLeftDownPoint.y) <= halfH);

    if (isDblClick) {
      mLastLeftDownAt = {};
      mLastLeftDownWindow = {};
    } else {
      mLastLeftDownAt = now;
      mLastLeftDownPoint = screenPoint;
      mLastLeftDownWindow = target;
    }

    if (isNonClient) {
      SafeSendMessage(
        target,
        isDblClick ? WM_NCLBUTTONDBLCLK : WM_NCLBUTTONDOWN,
        static_cast<WPARAM>(hitTest),
        screenLParam);
    } else {
      SafeSendMessage(
        target,
        isDblClick ? WM_LBUTTONDBLCLK : WM_LBUTTONDOWN,
        wParam,
        clientLParam);
    }
  }
  if (up & 1u) {
    if (isNonClient) {
      SafeSendMessage(
        target, WM_NCLBUTTONUP, static_cast<WPARAM>(hitTest), screenLParam);
    } else {
      SafeSendMessage(target, WM_LBUTTONUP, wParam, clientLParam);
    }
  }

  if (down & 2u) {
    if (isNonClient) {
      SafeSendMessage(
        target, WM_NCRBUTTONDOWN, static_cast<WPARAM>(hitTest), screenLParam);
    } else {
      SafeSendMessage(target, WM_RBUTTONDOWN, wParam, clientLParam);
    }
  }
  if (up & 2u) {
    if (isNonClient) {
      SafeSendMessage(
        target, WM_NCRBUTTONUP, static_cast<WPARAM>(hitTest), screenLParam);
    } else {
      SafeSendMessage(target, WM_RBUTTONUP, wParam, clientLParam);
      SafeSendMessage(
        target,
        WM_CONTEXTMENU,
        reinterpret_cast<WPARAM>(target),
        screenLParam);
    }
  }

  if (down & 4u) {
    if (isNonClient) {
      SafeSendMessage(
        target, WM_NCMBUTTONDOWN, static_cast<WPARAM>(hitTest), screenLParam);
    } else {
      SafeSendMessage(target, WM_MBUTTONDOWN, wParam, clientLParam);
    }
  }
  if (up & 4u) {
    if (isNonClient) {
      SafeSendMessage(
        target, WM_NCMBUTTONUP, static_cast<WPARAM>(hitTest), screenLParam);
    } else {
      SafeSendMessage(target, WM_MBUTTONUP, wParam, clientLParam);
    }
  }
}

bool HWNDPageSource::CanClearUserInput() const { return false; }

bool HWNDPageSource::CanClearUserInput(PageID) const { return false; }

void HWNDPageSource::ClearUserInput(PageID) {
  // nothing to do here
}

void HWNDPageSource::ClearUserInput() {
  // nothing to do here
}

std::optional<PixelRect> HWNDPageSource::GetClientArea(
  const PixelSize& captureSize) const {
  if (mOptions.mCaptureArea != CaptureArea::ClientArea) {
    dprint("{} called, but capture area is not client area", __FUNCTION__);
    VDXROVR_BREAK;
    return {};
  }

  if (IsIconic(mCaptureWindow)) {
    return {};
  }

  RECT clientRect;
  if (!GetClientRect(mCaptureWindow, &clientRect)) {
    return {};
  }
  RECT windowRect;
  if (
    DwmGetWindowAttribute(
      mCaptureWindow,
      DWMWA_EXTENDED_FRAME_BOUNDS,
      &windowRect,
      sizeof(windowRect))
    != S_OK) {
    return {};
  }
  MapWindowPoints(
    HWND_DESKTOP, mCaptureWindow, reinterpret_cast<POINT*>(&windowRect), 2);

  const auto windowWidth = windowRect.right - windowRect.left;
  const auto scale = captureSize.Width<float>() / windowWidth;

  return Geometry2D::Rect<float> {
    {
      (clientRect.left - windowRect.left) * scale,
      (clientRect.top - windowRect.top) * scale,
    },
    {
      (clientRect.right - clientRect.left) * scale,
      (clientRect.bottom - clientRect.top) * scale,
    }}
    .Rounded<uint32_t>()
    .Clamped(captureSize);
}

void HWNDPageSource::InstallWindowHooks(HWND target) {
  if (mHooks.contains(target)) {
    return;
  }

  BOOL is32Bit {FALSE};
  {
    DWORD processID {};
    GetWindowThreadProcessId(target, &processID);
    winrt::handle process {
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, processID)};
    if (!process) {
      return;
    }
    winrt::check_bool(IsWow64Process(process.get(), &is32Bit));
  }

  if (!is32Bit) {
    // Natively use SetWindowsHookEx()
    mHooks[target].mHooks64 = WindowCaptureControl::InstallHooks(target);
    return;
  }

  // We need a 32-bit subprocess to install our hook

  const auto helper = (Filesystem::GetRuntimeDirectory()
                       / RuntimeFiles::WINDOW_CAPTURE_HOOK_32BIT_HELPER)
                        .wstring();
  const auto commandLine = std::format(
    L"{} {}",
    reinterpret_cast<uint64_t>(target),
    static_cast<uint64_t>(GetCurrentProcessId()));

  SHELLEXECUTEINFOW shellExecuteInfo {
    .cbSize = sizeof(SHELLEXECUTEINFOW),
    .fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS,
    .lpVerb = L"open",
    .lpFile = helper.c_str(),
    .lpParameters = commandLine.c_str(),
  };
  winrt::check_bool(ShellExecuteExW(&shellExecuteInfo));

  mHooks[target].mHook32Subprocess.attach(shellExecuteInfo.hProcess);
}

PageIndex HWNDPageSource::GetPageCount() const {
  return WGCRenderer::HaveCaptureItem() ? 1 : 0;
}

std::vector<PageID> HWNDPageSource::GetPageIDs() const { return {mPageID}; }

std::optional<PreferredSize> HWNDPageSource::GetPreferredSize(PageID) {
  return WGCRenderer::GetPreferredSize();
}

task<void>
HWNDPageSource::RenderPage(RenderContext rc, PageID, PixelRect rect) {
  WGCRenderer::Render(rc.GetRenderTarget(), rect);
  co_return;
}

std::optional<std::string> HWNDPageSource::GetPersistentIDForPage(
  PageID) const {
  return std::nullopt;
}

std::optional<PageID> HWNDPageSource::GetPageIDFromPersistentID(
  std::string_view) const {
  return std::nullopt;
}

}// namespace VDXROVR
