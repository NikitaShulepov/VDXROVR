// VDXROVR
//
// Copyright (c) 2025 Fred Emmott <fred@fredemmott.com>
//
// This program is open source; see the LICENSE file in the root of the
// OpenKneeboard repository.
#include "detours-ext.hpp"

#include <VDXROVR/WindowCaptureControl.hpp>

#include <VDXROVR/config.hpp>
#include <VDXROVR/dprint.hpp>

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>

#include <windowsx.h>

using namespace VDXROVR;

namespace {
struct InjectedPoint {
  HWND mHwnd;
  POINT mScreenPoint;
};
}// namespace

static unsigned int gInjecting = 0;
static bool gHasInjected = false;
static std::chrono::steady_clock::time_point gLastInjectedAt {};
static std::optional<InjectedPoint> gInjectedPoint;
static uint32_t gInjectedButtons = 0;
static std::atomic_flag gHaveDetours;
static HWND gTopLevelWindow {};

auto& FunctionTable() {
  static struct {
    decltype(&GetForegroundWindow) gPFN_GetForegroundWindow =
      &GetForegroundWindow;
    decltype(&SetForegroundWindow) gPFN_SetForegroundWindow =
      &SetForegroundWindow;
    decltype(&GetActiveWindow) gPFN_GetActiveWindow = &GetActiveWindow;
    decltype(&GetCursorPos) gPFN_GetCursorPos = &GetCursorPos;
    decltype(&GetPhysicalCursorPos) gPFN_GetPhysicalCursorPos =
      &GetPhysicalCursorPos;
    decltype(&GetMessagePos) gPFN_GetMessagePos = &GetMessagePos;
    decltype(&GetFocus) gPFN_GetFocus = &GetFocus;
    decltype(&GetKeyState) gPFN_GetKeyState = &GetKeyState;
    decltype(&GetAsyncKeyState) gPFN_GetAsyncKeyState = &GetAsyncKeyState;
    decltype(&IsWindowEnabled) gPFN_IsWindowEnabled = &IsWindowEnabled;
    decltype(&IsWindowVisible) gPFN_IsWindowVisible = &IsWindowVisible;
    decltype(&WindowFromPoint) gPFN_WindowFromPoint = &WindowFromPoint;
  } sData {};
  return sData;
}

static HWND gLastSetForegroundWindow {};

static bool ShouldInject() {
  if (!gTopLevelWindow) {
    return false;
  }
  if (gInjecting > 0) {
    return true;
  }
  if (!gHasInjected) {
    return false;
  }
  const auto elapsed = std::chrono::steady_clock::now() - gLastInjectedAt;
  return elapsed >= std::chrono::milliseconds(0)
    && elapsed < std::chrono::milliseconds(25);
}

static bool HasActiveInjectedPoint() {
  return gInjectedPoint.has_value() && ShouldInject();
}

static bool BelongsToCapturedWindow(HWND hwnd) {
  if (!hwnd || !gTopLevelWindow) {
    return false;
  }
  if (hwnd == gTopLevelWindow) {
    return true;
  }
  if (GetAncestor(hwnd, GA_ROOTOWNER) == gTopLevelWindow) {
    return true;
  }
  return GetWindow(hwnd, GW_OWNER) == gTopLevelWindow;
}

static BOOL WINAPI SetForegroundWindow_Hook(HWND hwnd) {
  gLastSetForegroundWindow = hwnd;
  if (gInjecting > 0 && gTopLevelWindow) {
    return TRUE;
  }
  return FunctionTable().gPFN_SetForegroundWindow(hwnd);
}

static HWND WINAPI GetForegroundWindow_Hook() {
  if (ShouldInject()) {
    return gLastSetForegroundWindow ? gLastSetForegroundWindow : gTopLevelWindow;
  }
  return FunctionTable().gPFN_GetForegroundWindow();
}

static HWND WINAPI GetActiveWindow_Hook() {
  if (ShouldInject()) {
    return gLastSetForegroundWindow ? gLastSetForegroundWindow : gTopLevelWindow;
  }
  return FunctionTable().gPFN_GetActiveWindow();
}

static BOOL WINAPI GetCursorPos_Hook(LPPOINT lpPoint) {
  if (lpPoint && HasActiveInjectedPoint()) {
    *lpPoint = gInjectedPoint->mScreenPoint;
    return TRUE;
  }
  return FunctionTable().gPFN_GetCursorPos(lpPoint);
}

static BOOL WINAPI GetPhysicalCursorPos_Hook(LPPOINT lpPoint) {
  if (lpPoint && HasActiveInjectedPoint()) {
    *lpPoint = gInjectedPoint->mScreenPoint;
    return TRUE;
  }
  return FunctionTable().gPFN_GetPhysicalCursorPos(lpPoint);
}

static DWORD WINAPI GetMessagePos_Hook() {
  if (HasActiveInjectedPoint()) {
    const auto x = static_cast<DWORD>(
      static_cast<uint16_t>(gInjectedPoint->mScreenPoint.x));
    const auto y = static_cast<DWORD>(
      static_cast<uint16_t>(gInjectedPoint->mScreenPoint.y));
    return x | (y << 16);
  }
  return FunctionTable().gPFN_GetMessagePos();
}

static HWND WINAPI GetFocus_Hook() {
  if (ShouldInject()) {
    if (gInjectedPoint && gInjectedPoint->mHwnd) {
      return gInjectedPoint->mHwnd;
    }
    return gLastSetForegroundWindow ? gLastSetForegroundWindow : gTopLevelWindow;
  }
  return FunctionTable().gPFN_GetFocus();
}

static SHORT WINAPI GetKeyState_Hook(int nVirtKey) {
  if (gInjecting > 0 && gTopLevelWindow) {
    if (nVirtKey == VK_LBUTTON) {
      return (gInjectedButtons & 1u) ? static_cast<SHORT>(0x8000) : 0;
    }
    if (nVirtKey == VK_RBUTTON) {
      return (gInjectedButtons & 2u) ? static_cast<SHORT>(0x8000) : 0;
    }
    if (nVirtKey == VK_MBUTTON) {
      return (gInjectedButtons & 4u) ? static_cast<SHORT>(0x8000) : 0;
    }
  }
  return FunctionTable().gPFN_GetKeyState(nVirtKey);
}

static SHORT WINAPI GetAsyncKeyState_Hook(int vKey) {
  if (gInjecting > 0 && gTopLevelWindow) {
    if (vKey == VK_LBUTTON) {
      return (gInjectedButtons & 1u) ? static_cast<SHORT>(0x8000) : 0;
    }
    if (vKey == VK_RBUTTON) {
      return (gInjectedButtons & 2u) ? static_cast<SHORT>(0x8000) : 0;
    }
    if (vKey == VK_MBUTTON) {
      return (gInjectedButtons & 4u) ? static_cast<SHORT>(0x8000) : 0;
    }
  }
  return FunctionTable().gPFN_GetAsyncKeyState(vKey);
}

static BOOL WINAPI IsWindowEnabled_Hook(HWND hwnd) {
  if (ShouldInject() && BelongsToCapturedWindow(hwnd)) {
    return TRUE;
  }
  return FunctionTable().gPFN_IsWindowEnabled(hwnd);
}

static BOOL WINAPI IsWindowVisible_Hook(HWND hwnd) {
  if (ShouldInject() && BelongsToCapturedWindow(hwnd)) {
    return TRUE;
  }
  return FunctionTable().gPFN_IsWindowVisible(hwnd);
}

static HWND WINAPI WindowFromPoint_Hook(POINT point) {
  if (HasActiveInjectedPoint()) {
    return gInjectedPoint->mHwnd;
  }
  return FunctionTable().gPFN_WindowFromPoint(point);
}

static void InstallDetours() {
  if (gHaveDetours.test_and_set()) {
    return;
  }

  dprint("Installing detours");
  const DetourTransaction transaction;
  auto& funcs = FunctionTable();
  DetourAttach(&funcs.gPFN_GetForegroundWindow, &GetForegroundWindow_Hook);
  DetourAttach(&funcs.gPFN_SetForegroundWindow, &SetForegroundWindow_Hook);
  DetourAttach(&funcs.gPFN_GetActiveWindow, &GetActiveWindow_Hook);
  DetourAttach(&funcs.gPFN_GetCursorPos, &GetCursorPos_Hook);
  DetourAttach(&funcs.gPFN_GetPhysicalCursorPos, &GetPhysicalCursorPos_Hook);
  DetourAttach(&funcs.gPFN_GetMessagePos, &GetMessagePos_Hook);
  DetourAttach(&funcs.gPFN_GetFocus, &GetFocus_Hook);
  DetourAttach(&funcs.gPFN_GetKeyState, &GetKeyState_Hook);
  DetourAttach(&funcs.gPFN_GetAsyncKeyState, &GetAsyncKeyState_Hook);
  DetourAttach(&funcs.gPFN_IsWindowEnabled, &IsWindowEnabled_Hook);
  DetourAttach(&funcs.gPFN_IsWindowVisible, &IsWindowVisible_Hook);
  DetourAttach(&funcs.gPFN_WindowFromPoint, &WindowFromPoint_Hook);
}

static void UninstallDetours() {
  if (!gHaveDetours.test()) {
    return;
  }
  gHaveDetours.clear();

  dprint("Removing detours");
  const DetourTransaction transaction;
  auto& funcs = FunctionTable();
  DetourDetach(&funcs.gPFN_GetForegroundWindow, &GetForegroundWindow_Hook);
  DetourDetach(&funcs.gPFN_SetForegroundWindow, &SetForegroundWindow_Hook);
  DetourDetach(&funcs.gPFN_GetActiveWindow, &GetActiveWindow_Hook);
  DetourDetach(&funcs.gPFN_GetCursorPos, &GetCursorPos_Hook);
  DetourDetach(&funcs.gPFN_GetPhysicalCursorPos, &GetPhysicalCursorPos_Hook);
  DetourDetach(&funcs.gPFN_GetMessagePos, &GetMessagePos_Hook);
  DetourDetach(&funcs.gPFN_GetFocus, &GetFocus_Hook);
  DetourDetach(&funcs.gPFN_GetKeyState, &GetKeyState_Hook);
  DetourDetach(&funcs.gPFN_GetAsyncKeyState, &GetAsyncKeyState_Hook);
  DetourDetach(&funcs.gPFN_IsWindowEnabled, &IsWindowEnabled_Hook);
  DetourDetach(&funcs.gPFN_IsWindowVisible, &IsWindowVisible_Hook);
  DetourDetach(&funcs.gPFN_WindowFromPoint, &WindowFromPoint_Hook);
}

static bool ProcessControlMessage(
  HWND,
  unsigned int message,
  const WPARAM wParam,
  const LPARAM lParam) {
  static UINT sControlMessage =
    RegisterWindowMessageW(WindowCaptureControl::WindowMessageName);

  if (message != sControlMessage) {
    return false;
  }

  using WParam = WindowCaptureControl::WParam;
  switch (static_cast<WParam>(wParam)) {
    case WParam::Initialize:
      gTopLevelWindow = reinterpret_cast<HWND>(lParam);
      InstallDetours();
      break;
    case WParam::StartInjection:
      gInjecting = 1;
      gHasInjected = true;
      gTopLevelWindow = reinterpret_cast<HWND>(lParam);
      gLastSetForegroundWindow = gTopLevelWindow;
      gLastInjectedAt = std::chrono::steady_clock::now();
      InstallDetours();
      break;
    case WParam::EndInjection:
      gInjecting = 0;
      if (lParam != 0) {
        gHasInjected = false;
        gInjectedPoint.reset();
        gInjectedButtons = 0;
      } else {
        gLastInjectedAt = std::chrono::steady_clock::now();
      }
      break;
  }

  return true;
}

static void UpdateInjectedButtonsFromWParam(WPARAM wParam) {
  uint32_t buttons = 0;
  if (wParam & MK_LBUTTON) {
    buttons |= 1u;
  }
  if (wParam & MK_RBUTTON) {
    buttons |= 2u;
  }
  if (wParam & MK_MBUTTON) {
    buttons |= 4u;
  }
  gInjectedButtons = buttons;
}

static bool
ProcessMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  if (ProcessControlMessage(hwnd, message, wParam, lParam)) {
    return true;
  }

  if (!gInjecting) {
    return false;
  }

  switch (message) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK: {
      const POINT clientPoint {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      POINT screenPoint {clientPoint};
      ClientToScreen(hwnd, &screenPoint);
      gInjectedPoint = InjectedPoint {
        .mHwnd = hwnd,
        .mScreenPoint = screenPoint,
      };
      UpdateInjectedButtonsFromWParam(wParam);
      if (message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK) {
        gInjectedButtons |= 1u;
      } else if (message == WM_LBUTTONUP) {
        gInjectedButtons &= ~1u;
      } else if (message == WM_RBUTTONDOWN || message == WM_RBUTTONDBLCLK) {
        gInjectedButtons |= 2u;
      } else if (message == WM_RBUTTONUP) {
        gInjectedButtons &= ~2u;
      } else if (message == WM_MBUTTONDOWN || message == WM_MBUTTONDBLCLK) {
        gInjectedButtons |= 4u;
      } else if (message == WM_MBUTTONUP) {
        gInjectedButtons &= ~4u;
      }
      gHasInjected = true;
      gLastInjectedAt = std::chrono::steady_clock::now();
    }
      return false;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_NCMOUSEMOVE:
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONUP:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCRBUTTONDOWN:
    case WM_NCRBUTTONUP:
    case WM_NCMBUTTONDOWN:
    case WM_NCMBUTTONUP: {
      const POINT screenPoint {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      gInjectedPoint = InjectedPoint {
        .mHwnd = hwnd,
        .mScreenPoint = screenPoint,
      };
      if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
        UpdateInjectedButtonsFromWParam(GET_KEYSTATE_WPARAM(wParam));
      }
      gHasInjected = true;
      gLastInjectedAt = std::chrono::steady_clock::now();
    }
      return false;
    case WM_MOUSELEAVE:
    case WM_NCMOUSELEAVE:
      return true;
    default:
      return false;
  }
}

extern "C" __declspec(dllexport) LRESULT CALLBACK
GetMsgProc_WindowCaptureHook(int code, WPARAM wParam, LPARAM lParam) {
  auto& msg = *reinterpret_cast<PMSG>(lParam);

  TraceLoggingThreadActivity<gTraceProvider> activity;
  TraceLoggingWriteStart(
    activity,
    "GetMsgProc",
    TraceLoggingValue(msg.message, "message"),
    TraceLoggingValue(msg.wParam, "wParam"),
    TraceLoggingValue(msg.lParam, "lParam"));

  if (ProcessMessage(msg.hwnd, msg.message, msg.wParam, msg.lParam)) {
    msg.message = WM_NULL;
    TraceLoggingWriteStop(
      activity, "GetMsgProc", TraceLoggingValue("Hooked", "Result"));
    return 0;
  }

  TraceLoggingWriteStop(
    activity, "GetMsgProc", TraceLoggingValue("CallNextHookEx", "Result"));
  return CallNextHookEx(NULL, code, wParam, lParam);
}

extern "C" __declspec(dllexport) LRESULT CALLBACK
CallWndProc_WindowCaptureHook(int code, WPARAM wParam, LPARAM lParam) {
  auto& msg = *reinterpret_cast<PCWPSTRUCT>(lParam);

  TraceLoggingThreadActivity<gTraceProvider> activity;
  TraceLoggingWriteStart(
    activity,
    "CallWndProc",
    TraceLoggingValue(msg.message, "message"),
    TraceLoggingValue(msg.wParam, "wParam"),
    TraceLoggingValue(msg.lParam, "lParam"));

  if (ProcessMessage(msg.hwnd, msg.message, msg.wParam, msg.lParam)) {
    TraceLoggingWriteStop(
      activity, "CallWndProc", TraceLoggingValue("Hooked", "Result"));
    return 0;
  }

  TraceLoggingWriteStop(
    activity, "CallWndProc", TraceLoggingValue("CallNextHook", "Result"));
  return CallNextHookEx(NULL, code, wParam, lParam);
}

namespace VDXROVR {

/* PS >
 * [System.Diagnostics.Tracing.EventSource]::new("VDXROVR.WindowCaptureHook")
 * 46ec6965-f0f3-407a-8fce-0d3b13aebf9a
 */
TRACELOGGING_DEFINE_PROVIDER(
  gTraceProvider,
  "VDXROVR.WindowCaptureHook",
  (0x46ec6965, 0xf0f3, 0x407a, 0x8f, 0xce, 0x0d, 0x3b, 0x13, 0xae, 0xbf, 0x9a));

}// namespace VDXROVR

static std::wstring GetProgramPath() {
  wchar_t buffer[1024];
  const auto pathLen = GetModuleFileNameW(NULL, buffer, std::size(buffer));
  return {buffer, pathLen};
}

BOOL WINAPI DllMain(HINSTANCE, const DWORD dwReason, const LPVOID reserved) {
  switch (dwReason) {
    case DLL_PROCESS_ATTACH:
      TraceLoggingRegister(gTraceProvider);
      DPrintSettings::Set({.prefix = "WindowCaptureHook"});

      dprint(
        L"Attached to {}-bit process {} ({})",
        sizeof(void*) * 8,
        GetProgramPath(),
        GetCurrentProcessId());
      break;
    case DLL_PROCESS_DETACH:
      dprint(
        L"Detaching from process {} ({})",
        GetProgramPath(),
        GetCurrentProcessId());
      TraceLoggingUnregister(gTraceProvider);
      // Per https://docs.microsoft.com/en-us/windows/win32/dlls/dllmain :
      //
      // - lpreserved is NULL if DLL is being unloaded, non-null if the process
      //   is terminating.
      // - if the process is terminating, it is unsafe to attempt to cleanup
      //   heap resources, and they *should* leave resource reclamation to the
      //   kernel; our destructors etc may depend on dlls that have already
      //   been unloaded.
      if (!reserved) {
        UninstallDetours();
      }
      break;
  }
  return TRUE;
}
