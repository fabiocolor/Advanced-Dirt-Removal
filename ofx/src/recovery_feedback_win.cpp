#include "recovery_feedback.h"
#include "diagnostic_log.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <list>
#include <mutex>
#include <system_error>
#include <thread>

namespace recovery_feedback {
namespace {
constexpr wchar_t panelClass[] = L"FabioColor.ADR.RecoveryProgress";
constexpr UINT_PTR refreshTimer = 1;
constexpr int actionButton = 100;
constexpr int progressControl = 101;
constexpr COLORREF background = RGB(33, 35, 39);
constexpr COLORREF secondary = RGB(174, 180, 190);
constexpr COLORREF foreground = RGB(237, 239, 243);
constexpr COLORREF accent = RGB(104, 166, 213);

struct Panel {
 std::shared_ptr<State> state;
 HWND owner = nullptr;
 HWND window = nullptr, status = nullptr, details = nullptr, hint = nullptr, progress = nullptr, button = nullptr;
 HFONT font = nullptr;
 std::chrono::steady_clock::time_point opened = std::chrono::steady_clock::now();
 std::atomic<bool> stop{false}, exited{false};
 std::thread thread;
 bool marquee = false;
 const char* closeReason = nullptr;
 int progressPercent = 0, animationOffset = 0;
 HBRUSH backdrop = nullptr;
};

std::mutex panelsMutex;
std::list<Panel> panels;

bool isBusy(int phase) {
 return phase == State::Queued || phase == State::Running;
}

void refresh(Panel& panel) {
 auto& state = *panel.state;
 const int phase = state.phase.load();
 const int total = state.total.load();
 const int done = std::clamp(state.done.load(), 0, std::max(0, total));
 const bool busy = isBusy(phase);
 const bool cancelling = busy && state.cancel.load();
 const int percent = total > 0 ? static_cast<int>(100LL * done / total) : 0;
 const double elapsed = busy
  ? std::chrono::duration<double>(std::chrono::steady_clock::now() - panel.opened).count()
  : state.seconds.load();

 wchar_t status[192]{};
 MultiByteToWideChar(CP_UTF8, 0, statusText(state).c_str(), -1, status, 192);
 wchar_t details[128]{};
 std::swprintf(details, 128, L"Elapsed: %.1f seconds%ls", elapsed, cancelling ? L" (stopping at a safe boundary)" : L"");

 panel.marquee = phase == State::Queued;
 panel.progressPercent = percent;
 panel.animationOffset = static_cast<int>(elapsed * 8) % 12;
 InvalidateRect(panel.progress, nullptr, FALSE);
 SetWindowTextW(panel.status, status);
 SetWindowTextW(panel.details, details);
 wchar_t hint[192]{};
 if (const char* text = queuedHint(state, elapsed)) MultiByteToWideChar(CP_UTF8, 0, text, -1, hint, 192);
 SetWindowTextW(panel.hint, hint);
 // After Cancel the button closes the panel; running work keeps stopping in the background.
 SetWindowTextW(panel.button, busy && !cancelling ? L"Cancel" : L"Close");
 EnableWindow(panel.button, TRUE);
}

void fill(HDC dc, const RECT& rect, COLORREF color) {
 SetDCBrushColor(dc, color);
 FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
 if (message == WM_NCCREATE) {
  const auto* info = reinterpret_cast<CREATESTRUCTW*>(lParam);
  SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(info->lpCreateParams));
 }
 auto* panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
 if (panel) {
  switch (message) {
   case WM_ERASEBKGND: {
    RECT rect{};
    GetClientRect(window, &rect);
    fill(reinterpret_cast<HDC>(wParam), rect, background);
    return 1;
   }
   case WM_CTLCOLORSTATIC: {
    const auto dc = reinterpret_cast<HDC>(wParam);
    const auto control = reinterpret_cast<HWND>(lParam);
    SetTextColor(dc, control == panel->details || control == panel->hint ? secondary : foreground);
    SetBkColor(dc, background);
    return reinterpret_cast<LRESULT>(panel->backdrop);
   }
   case WM_DRAWITEM: {
    const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
    if (item.CtlID == progressControl) {
     fill(item.hDC, item.rcItem, RGB(57, 62, 71));
     RECT bar = item.rcItem;
     const LONG width = bar.right - bar.left;
     if (panel->marquee) {
      const LONG segment = width / 4;
      const int step = panel->animationOffset;
      bar.left += (width - segment) * (step <= 6 ? step : 12 - step) / 6;
      bar.right = bar.left + segment;
     } else {
      bar.right = bar.left + width * panel->progressPercent / 100;
     }
     fill(item.hDC, bar, accent);
     return TRUE;
    }
    if (item.CtlID == actionButton) {
     const bool disabled = (item.itemState & ODS_DISABLED) != 0;
     const bool pressed = (item.itemState & ODS_SELECTED) != 0;
     fill(item.hDC, item.rcItem, pressed ? RGB(65, 79, 94) : RGB(48, 52, 59));
     RECT label = item.rcItem;
     wchar_t text[16]{};
     GetWindowTextW(item.hwndItem, text, 16);
     const auto previousFont = SelectObject(item.hDC, panel->font);
     SetBkMode(item.hDC, TRANSPARENT);
     SetTextColor(item.hDC, disabled ? secondary : foreground);
     DrawTextW(item.hDC, text, -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
     if (previousFont) SelectObject(item.hDC, previousFont);
     if (item.itemState & ODS_FOCUS) {
      InflateRect(&label, -3, -3);
      DrawFocusRect(item.hDC, &label);
     }
     return TRUE;
    }
    break;
   }
   case WM_COMMAND:
    if (LOWORD(wParam) != actionButton || HIWORD(wParam) != BN_CLICKED) break;
    [[fallthrough]];
   case WM_CLOSE:
    // The first click cancels; a second click always closes, even if the host never renders again.
    if (isBusy(panel->state->phase.load()) && !panel->state->cancel.load()) {
     requestCancel(*panel->state);
     refresh(*panel);
    } else {
     panel->closeReason = message == WM_CLOSE ? "closed from its title bar" : "closed with its button";
     DestroyWindow(window);
    }
    return 0;
   case WM_TIMER:
    if (panel->stop.load() || panel->state->phase.load() == State::Complete) {
     panel->closeReason = panel->stop.load() ? "replaced or shut down" : "work complete";
     DestroyWindow(window);
    }
    else refresh(*panel);
    return 0;
   case WM_DESTROY:
    adrlog::info(std::string("progress panel \"") + panel->state->title + "\" " +
                 (panel->closeReason ? panel->closeReason : "destroyed by Windows"));
    PostQuitMessage(0);
    return 0;
  }
 }
 return DefWindowProcW(window, message, wParam, lParam);
}

HINSTANCE module() {
 HMODULE instance = nullptr;
 GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(panelClass), &instance);
 return instance;
}

// Run the Win32 message loop independently so a synchronous host render can
// neither freeze the progress bar nor prevent a cancel request.
void runPanel(Panel& panel) {
 const HINSTANCE instance = module();
 if (!instance) return;
 WNDCLASSW windowClass{};
 windowClass.lpfnWndProc = windowProc;
 windowClass.hInstance = instance;
 windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
 windowClass.lpszClassName = panelClass;
 if (!RegisterClassW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;

 const HWND owner = IsWindow(panel.owner) ? panel.owner : nullptr;
 const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
 const auto px = [dpi](int size) { return MulDiv(size, dpi ? dpi : 96, 96); };
 const DWORD style = WS_CAPTION | WS_SYSMENU;
 // No owner: Windows shares an owner's input queue with its owned windows, so
 // while work runs on the host's UI thread (the Figue shot check) an owned panel
 // could not take the Cancel click. Topmost keeps it above the host instead.
 const DWORD extraStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
 RECT size{0, 0, px(470), px(184)};
 AdjustWindowRectExForDpi(&size, style, FALSE, extraStyle, dpi ? dpi : 96);
 RECT anchor{};
 if (!owner || !GetWindowRect(owner, &anchor)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &anchor, 0);
 const int width = size.right - size.left, height = size.bottom - size.top;
 wchar_t title[128]{};
 MultiByteToWideChar(CP_UTF8, 0, panel.state->title.c_str(), -1, title, 128);
 panel.window = CreateWindowExW(extraStyle, panelClass, title, style,
  anchor.left + (anchor.right - anchor.left - width) / 2,
  anchor.top + (anchor.bottom - anchor.top - height) / 2,
  width, height, nullptr, nullptr, instance, &panel);
 if (!panel.window) return;
 panel.backdrop = CreateSolidBrush(background);
 const BOOL darkCaption = TRUE;
 DwmSetWindowAttribute(panel.window, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkCaption, sizeof(darkCaption));

 const auto child = [&](const wchar_t* cls, DWORD flags, int x, int y, int w, int h, int id = 0) {
  return CreateWindowExW(0, cls, L"", WS_CHILD | WS_VISIBLE | flags,
   px(x), px(y), px(w), px(h), panel.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
 };
 panel.status = child(L"STATIC", SS_NOPREFIX, 16, 16, 438, 22);
 panel.progress = child(L"STATIC", SS_OWNERDRAW, 16, 46, 438, 8, progressControl);
 panel.details = child(L"STATIC", SS_NOPREFIX, 16, 69, 438, 22);
 panel.hint = child(L"STATIC", SS_NOPREFIX, 16, 96, 438, 40);
 panel.button = child(L"BUTTON", BS_OWNERDRAW, 354, 142, 100, 28, actionButton);
 if (panel.status && panel.details && panel.hint && panel.progress && panel.button &&
     SetTimer(panel.window, refreshTimer, 100, nullptr)) {
  panel.font = CreateFontW(-px(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
   DEFAULT_PITCH, L"Segoe UI");
  for (HWND label : {panel.status, panel.details, panel.hint, panel.button})
   SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(panel.font), FALSE);
  refresh(panel);
  ShowWindow(panel.window, SW_SHOWNOACTIVATE);
  panel.state->presented = IsWindowVisible(panel.window) != FALSE;

  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
   TranslateMessage(&message);
   DispatchMessageW(&message);
  }
 }
 if (IsWindow(panel.window)) DestroyWindow(panel.window);
 if (panel.font) DeleteObject(panel.font);
 if (panel.backdrop) DeleteObject(panel.backdrop);
 panel.state->presented = false;
}

// The host's largest visible unowned window, for callbacks made while another
// application, or none, is in the foreground.
HWND hostWindow() {
 struct Search { HWND best = nullptr; LONG area = 0; } search;
 EnumWindows([](HWND window, LPARAM data) -> BOOL {
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  RECT rect{};
  if (pid == GetCurrentProcessId() && IsWindowVisible(window) && !GetWindow(window, GW_OWNER) && GetWindowRect(window, &rect)) {
   auto& found = *reinterpret_cast<Search*>(data);
   const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
   if (area > found.area) { found.best = window; found.area = area; }
  }
  return TRUE;
 }, reinterpret_cast<LPARAM>(&search));
 return search.best;
}
}

void show(const std::shared_ptr<State>& state) {
 HWND owner = GetActiveWindow();
 if (!owner) owner = GetForegroundWindow();
 DWORD pid = 0;
 GetWindowThreadProcessId(owner, &pid);
 if (pid != GetCurrentProcessId()) owner = hostWindow();
 if (!owner) {
  adrlog::info("progress panel \"" + state->title + "\" not shown: the host has no visible window");
  return;
 }

 std::lock_guard<std::mutex> lock(panelsMutex);
 for (auto it = panels.begin(); it != panels.end();) {
  if (it->exited.load()) {
   it->thread.join();
   it = panels.erase(it);
  } else {
   if (!isBusy(it->state->phase.load())) it->stop = true;
   ++it;
  }
 }
 panels.emplace_back();
 auto& panel = panels.back();
 panel.state = state;
 panel.owner = owner;
 try {
  panel.thread = std::thread([&panel] {
   runPanel(panel);
   panel.exited = true;
  });
 } catch (const std::system_error&) {
  panels.pop_back();
 }
}

void shutdown() {
 std::lock_guard<std::mutex> lock(panelsMutex);
 for (auto& panel : panels) panel.stop = true;
 for (auto& panel : panels) panel.thread.join();
 panels.clear();
 if (auto instance = module()) UnregisterClassW(panelClass, instance);
}
}
