#pragma once

#include <imgui.h>

#include <string>

// The look: monochrome — near-black surfaces in a few steps, grey text,
// white only for what's selected or pressed. Sizes are in pixels at 100 %
// and scaled by the screen's scale (ui::s()).
namespace ui {

namespace col {
constexpr ImU32 bg0 = IM_COL32(24, 24, 24, 255);     // window, panels, grid area
constexpr ImU32 tabStrip = IM_COL32(38, 38, 38, 255);  // the tab strip: lighter than the page under it
constexpr ImU32 tabLine = IM_COL32(58, 58, 58, 255);   // the strip's bottom edge and the active tab's outline
constexpr ImU32 bg1 =IM_COL32(15, 15, 15, 255);     // side panels, bars
constexpr ImU32 bg2 = IM_COL32(31, 31, 31, 255);     // tiles, fields, cards
constexpr ImU32 bg3 = IM_COL32(33, 33, 33, 255);     // hover
constexpr ImU32 bg4 = IM_COL32(43, 43, 43, 255);     // pressed, strong border
constexpr ImU32 line = IM_COL32(37, 37, 37, 255);    // separators, outlines
constexpr ImU32 text = IM_COL32(232, 232, 232, 255);
constexpr ImU32 text2 = IM_COL32(224, 224, 224, 255);  // secondary
constexpr ImU32 text3 = IM_COL32(192, 192, 192, 255);  // hints, disabled
constexpr ImU32 accent = IM_COL32(250, 250, 250, 255);  // selection
constexpr ImU32 warn = IM_COL32(200, 200, 200, 255);    // (still grey: a sign, not a color)
}  // namespace col

struct Fonts {
  ImFont* sans = nullptr;
  ImFont* sansBold = nullptr;  // the same, emboldened (section headers)
  ImFont* mono = nullptr;
};
extern Fonts fonts;

// Screen scale (1 at 100 %).
float s();
void setScale(float scale);
inline float px(float v) { return v * s(); }

void loadFonts();
void applyStyle();

// Sizes of the fonts in use (scaled).
std::string assetFile(const char* relative);  // a file of assets/
float textSize();   // body
float smallSize();  // labels, meta
float monoSize();   // numbers

enum class Icon {
  Search, Grid, List, Folder, FolderPlus, Collection, Plus, Gear, User, Store, Clock, Box, Warning, Trash,
  External, Reveal, Close, ChevronLeft, ChevronRight, ChevronDown, ChevronUp, Frame, Refresh, Import, Copy, Dots, Layers, Check, PanelLeft, PanelRight, Expand, Collapse, Eye, EyeOff,
  Pencil, Minus, Sort, Filter, Play, Pause, SkipStart, SkipEnd, StepBack, StepForward, Loop
};
// Menu entries with an icon before the label (ImGui's MenuItem / BeginMenu otherwise).
bool menuItem(const char* label, Icon icon, const char* shortcut = nullptr, bool selected = false, bool enabled = true);
bool beginMenu(const char* label, Icon icon, bool enabled = true);
void drawIcon(ImDrawList* dl, Icon icon, ImVec2 center, float size, ImU32 color);

// A square button with an icon; `on` keeps it lit.
bool iconButton(const char* id, Icon icon, float size, bool on = false, const char* tip = nullptr,
                bool enabled = true);
// A small toggle with a label, for rows of options ("ALL FBX OBJ").
bool chip(const char* label, bool on, float height = 0.0f);
// A checkbox with a label, the chips' size: a switch that's on or off.
bool checkChip(const char* label, bool on, float height = 0.0f);
float checkChipWidth(const char* label);
// A button: `primary` — white with dark text (one per screen: the main action).
bool button(const char* label, bool primary = false, float width = 0.0f, Icon icon = Icon::Check, bool withIcon = false);
// Grey capitals over a section; `right` — an icon button at its end (returns
// true when clicked).
bool sectionHeader(const char* label, Icon right = Icon::Plus, bool withButton = false, const char* tip = nullptr);
// The same with a chevron: a click on the row folds / unfolds `open`.
bool foldHeader(const char* label, bool& open, Icon right = Icon::Plus, bool withButton = false,
                const char* tip = nullptr);
// Text cut with "…" to fit `width`.
void textClipped(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color, const char* text, float width);
// Monospace text in the current window.
void mono(const char* fmt, ...);
void tooltip(const char* text);

// A tree row (the sidebar, Settings): icon, label, count on the right
// (-1: none); `chevron` 0 none, 1 closed, 2 open (a click on it toggles);
// `eye` 0 none, 1 shown, 2 hidden (a click on it gives RowState::Eye).
enum class RowState { None, Clicked, Toggled, Eye };
RowState sideRow(const char* id, Icon icon, const char* label, int count, bool selected, float indent, int chevron,
                 bool dim = false, int eye = 0);

// A fixed area of the window (no title, not movable), filled with `bg`.
void beginPanel(const char* id, ImVec2 pos, ImVec2 size, ImU32 bg, ImVec2 padding = ImVec2(0, 0),
                ImGuiWindowFlags extra = 0);
void endPanel();

}  // namespace ui
