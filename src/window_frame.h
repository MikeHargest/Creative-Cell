#pragma once
// The window without its system title bar: the app draws the tab strip, the
// icon and the window buttons in that place. What stays Windows': the resize
// borders, dragging by the strip's empty part (Aero Snap, double-click to
// maximize, the system menu on right click) and the shadow.
#include <windows.h>

#include <vector>

namespace winframe {
// Replaces the window procedure (chaining to the old one) and drops the
// title bar from the client-area calculation.
void install(HWND hwnd);

// Every frame, from the UI: the height of the draggable strip at the top of
// the window and the parts of it that are controls (tabs, buttons), all in
// client pixels. The rest of the strip drags the window.
void setCaption(float stripHeight, const std::vector<RECT>& controls);

// Called when the mouse moves over the draggable part (the UI should redraw).
extern void (*onActivity)();
}  // namespace winframe
