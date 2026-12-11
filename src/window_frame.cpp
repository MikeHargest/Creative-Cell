#include "window_frame.h"

#include <windowsx.h>

#include <cfloat>

#include <imgui.h>

namespace winframe {
void (*onActivity)() = nullptr;

namespace {
WNDPROC g_orig = nullptr;
float g_stripH = 0.0f;
std::vector<RECT> g_controls;

int metric(HWND h, int index) { return GetSystemMetricsForDpi(index, GetDpiForWindow(h)); }

// The thickness of the sizing frame (the window's edge to its client area).
int frameY(HWND h) { return metric(h, SM_CYFRAME) + metric(h, SM_CXPADDEDBORDER); }

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
  switch (msg) {
    case WM_NCCALCSIZE:
      if (w) {
        // The default calculation leaves the side and bottom borders; the
        // top is given back to the client area (that's where the strip is).
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(l);
        const LONG top = p->rgrc[0].top;
        const LRESULT r = CallWindowProcW(g_orig, h, msg, w, l);
        if (r != 0) return r;
        // (Maximized, the window is larger than the screen by its frame.)
        p->rgrc[0].top = IsZoomed(h) ? top + frameY(h) : top;
        return 0;
      }
      break;
    case WM_NCHITTEST: {
      const LRESULT hit = CallWindowProcW(g_orig, h, msg, w, l);
      if (hit != HTCLIENT) return hit;
      POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
      ScreenToClient(h, &pt);
      RECT rc;
      GetClientRect(h, &rc);
      if (!IsZoomed(h)) {
        // The top edge is client area now: its resize zone by hand.
        const int b = MulDiv(5, static_cast<int>(GetDpiForWindow(h)), 96);
        if (pt.y < b) {
          if (pt.x < b * 2) return HTTOPLEFT;
          if (pt.x >= rc.right - b * 2) return HTTOPRIGHT;
          return HTTOP;
        }
      }
      if (pt.y < static_cast<LONG>(g_stripH)) {
        for (const RECT& r : g_controls) {
          if (PtInRect(&r, pt)) return HTCLIENT;
        }
        return HTCAPTION;
      }
      return HTCLIENT;
    }
    case WM_NCMOUSEMOVE:
      // Over the draggable strip the client gets no mouse messages: the UI
      // is told where the pointer is, so a tab's hover ends when it leaves.
      if (ImGui::GetCurrentContext()) {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &pt);
        ImGui::GetIO().AddMousePosEvent(static_cast<float>(pt.x), static_cast<float>(pt.y));
        if (onActivity) onActivity();
      }
      break;
    default:
      break;
  }
  return CallWindowProcW(g_orig, h, msg, w, l);
}
}  // namespace

void install(HWND hwnd) {
  g_orig = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(proc)));
  // The new client-area rule applies from the next calculation.
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void setCaption(float stripHeight, const std::vector<RECT>& controls) {
  g_stripH = stripHeight;
  g_controls = controls;
}
}  // namespace winframe
