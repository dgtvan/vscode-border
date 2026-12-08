#include "project_list_hud.h"

#include "ai_cli.h"
#include "assistant_profile.h"
#include "codex_usage.h"
#include "favourites.h"
#include "focus_trace.h"
#include "hub_items.h"
#include "label_alias.h"
#include "layered_rendering.h"
#include "logger.h"
#include "monitor_scenario.h"
#include "note_editing.h"
#include "note_template.h"
#include "project_note.h"
#include "recents.h"
#include "taskbar_backdrop.h"
#include "vscode_cli.h"
#include "window_discovery.h"
#include "worktree_resolver.h"

#include <dwmapi.h>
#define _RICHEDIT_VER 0x0500 // Rich Edit 4.1 (Msftedit.dll): EM_GETTEXTEX, MSFTEDIT_CLASS
#include <richedit.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>

static const wchar_t* kProjectListHudClassName = L"VSCodeBorderProjectListHudWndClass";
static const int kProjectListGap = 6;
static const int kProjectListEdgeGrip = 14; // wide enough to reliably land a Ctrl+drag resize -- too
                                             // thin here and a slightly-off drag silently becomes a
                                             // DragMove instead (no visible feedback that resizing
                                             // didn't "take"), leaving manualWidth false so the width
                                             // keeps auto-fitting to content indefinitely
static const int kProjectListMinWidth = 130; // manual (drag-resize) lower bound -- no upper bound: the
                                              // user can size the HUD as wide as the band
static const int kProjectListAutoMaxWidth = 360; // auto-measured upper bound for the shared item/column
                                                  // width -- narrower so a single long label can't blow up
                                                  // the HUD when the user hasn't sized it by hand
static const int kProjectListMeasurePaddingX = 32;
static const int kReorderDragThreshold = 4; // pixels of movement before a plain left-click-on-an-item
                                             // commits to a reorder-drag instead of a click-to-activate
static const int kProjectListMinRowHeight = 18;
static const UINT kAppBarCallbackMsg = WM_APP + 1; // shell -> HUD AppBar notifications (ABN_*)
static const UINT_PTR kClaudePulseTimerId = 1; // repaints while >=1 item is ClaudeStatus::Working or
                                                // loading, to animate its indicator -- started/stopped
                                                // on demand, see UpdateProjectListHud
static const UINT kClaudePulseIntervalMs = 150;
static const UINT_PTR kItemTooltipTimerId = 2; // hover dwell before an item's label tooltip appears -- see
                                               // SyncItemTooltip
static const UINT kItemTooltipDelayMs = 400;
// Ring-spinner geometry shared by the Claude "Working" indicator and the
// loading-state indicator (see DrawHudItem): 8 cells around a 3x3 grid's
// perimeter (empty center), in clockwise order, one lit at a time.
static const int kRingCellSize = 4, kRingGap = 1, kRingStride = kRingCellSize + kRingGap;
static const int kRingSpan = 3 * kRingCellSize + 2 * kRingGap;
static const int kRingCells[8][2] = {
    {0, 0}, {1, 0}, {2, 0}, {2, 1}, {2, 2}, {1, 2}, {0, 2}, {0, 1},
};

// Usage rings (see ProjectListHudUsageRing): each profile's group is a chip
// in that profile's own background color (or none), holding its icon (if shown) and a rowHeight-square pair of
// rings, outer weekly and inner session.
static const int kUsageRingPad = 3, kUsageRingBadgeGap = 3, kUsageRingGap = 4;
static const double kUsageWarnPercent = 70, kUsageCriticalPercent = 90;
static const UINT kUsageUnavailablePulseMs = 1600; // one fade out and back in of the "!" (see DrawUsageRings)
static const COLORREF kUsageTrackColor = RGB(84, 89, 96),
                      kUsageOkColor = RGB(63, 174, 106), kUsageWarnColor = RGB(224, 165, 38),
                      kUsageCriticalColor = RGB(224, 81, 59), kUsageStaleColor = RGB(138, 148, 156);
static const wchar_t* kHudTooltipClassName = L"VSCodeBorderHudTooltipWndClass";
static const wchar_t* kUsageStripClassName = L"VSCodeBorderUsageStripWndClass";
static const int kHudTooltipPadX = 8, kHudTooltipPadY = 5, kHudTooltipGap = 4;
static const COLORREF kHudTooltipBackColor = RGB(43, 43, 43), kHudTooltipBorderColor = RGB(96, 96, 96),
                      kHudTooltipTextColor = RGB(235, 235, 235);

// The note popover (see ShowNoteEditor): a plain resizable window holding
// one large multiline text box and a Close button. kNoteSaveDelayMs is the
// idle gap after the last keystroke before the text is written -- short
// enough that nothing typed is ever more than a moment from being on disk,
// long enough not to rewrite notes.ini on every character.
static const wchar_t* kProjectNoteClassName = L"VSCodeBorderProjectNoteWndClass";
static const int kNoteDefaultWidth = 460, kNoteDefaultHeight = 300;
static const int kNotePad = 10, kNoteGap = 6, kNoteButtonWidth = 86, kNoteButtonHeight = 26;
// Wide enough for the bottom row to lay out without the buttons running
// into each other: Template and Undo from the left, Close from the right,
// with the padding and gap between them.
static const int kNoteMinWidth = 2 * kNotePad + 3 * kNoteButtonWidth + 3 * kNoteGap;
static const int kNoteMinHeight = 160;
static const int kNoteCloseButtonId = 1, kNoteTemplateButtonId = 2, kNoteUndoButtonId = 3;
static const UINT_PTR kNoteSaveTimerId = 1;
// Rich Edit reports its own text length and character ranges in characters;
// a note has no useful length limit, but EM_EXLIMITTEXT needs a number.
static const LONG kNoteTextLimit = 16 * 1024 * 1024;
// Edits are collected in memory as they happen and written to disk in one
// go once typing has been idle this long; an idle note writes nothing at
// all, since the timer only runs while there is something unsaved. Longer
// than it takes to type a word, so a burst of typing is one write rather
// than dozens -- the cost is that an unexpected death can lose up to this
// much, which the save on deactivate and the save on close otherwise cover.
static const UINT kNoteSaveDelayMs = 5000;
// How much of the note's own editing history the popover keeps, and how
// close together two edits have to be to count as one step back. Typing
// raises EN_CHANGE per keystroke, so without coalescing every Undo would
// give back a single character; a deliberate replacement (a template, an
// undo) is always its own step whatever the timing.
static const size_t kNoteUndoDepth = 200;
static const ULONGLONG kNoteUndoCoalesceMs = 700;

static HFONT CreateHudFont(int fontSize, int weight) {
    return CreateFontW(-fontSize, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

struct ProjectListHudState {
    std::vector<ProjectListHudEntry> entries;
    std::vector<RECT> itemRects; // per-entry rect within the HUD's own client area (local coords)
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int rowHeight = 0;
    int fontSize = 0;
    bool labelTextColorAuto = false;
    COLORREF labelTextColor = RGB(0, 0, 0);
    int normalOpacity = 255;
    int hoverOpacity = 255;
    bool activateOnHover = false;
    COLORREF claudeColorWorking = RGB(255, 159, 10);
    COLORREF claudeColorAttention = RGB(220, 38, 38);
    COLORREF claudeColorWaiting = RGB(52, 199, 89);
    bool claudeBorderColorAuto = true;
    COLORREF claudeBorderColor = RGB(255, 255, 255);
    bool showNewWindowButton = false;
    COLORREF newWindowButtonColor = RGB(0, 0, 0);
    std::vector<ProjectListHudUsageRing> usageRings;
    std::vector<RECT> usageRingRects; // within usageStrip's own client area
    HWND usageStrip = nullptr;  // the rings' own window, at the right end of the band (see SyncUsageStrip)
    int usageHoverRing = -1;    // ring group under the cursor, -1 for none
    bool usageTrackingMouseLeave = false;
    // One tooltip popup, shared by the two things that have one: a hovered
    // usage ring group and a hovered item whose label doesn't fit its chip
    // (see SyncUsageTooltip / SyncItemTooltip). `hudTooltipSource` says
    // which of them is showing, so neither can hide the other's.
    HWND hudTooltip = nullptr;
    enum TooltipSource { TooltipNone, TooltipItem, TooltipRing } hudTooltipSource = TooltipNone;
    std::wstring hudTooltipText;   // what it's showing, empty while hidden
    RECT hudTooltipAnchor = {};    // screen rect it sits above, i.e. what's hovered
    bool itemTooltipPending = false; // kItemTooltipTimerId is running: an item is hovered and its tooltip
                                     // is waiting out the dwell delay
    int itemTooltipPendingIndex = -1; // the item that dwell is for -- moving to another restarts it
    HFONT hudTooltipFont = nullptr;
    int hudTooltipFontSize = 0;
    RECT actionButtonRects[3] = {}; // indexed by HudActionButton; only the first ActionButtonCount are
                                     // valid -- see Rebuild*ItemRects. Not part of itemRects/entries: fixed
                                     // at the end, no drag-reorder. Button k's "index" for hover/click
                                     // purposes is the sentinel entries.size() + k.
    int hoverIndex = -1;
    bool trackingMouseLeave = false;
    bool hoverFocusActive = false;
    HWND previousForeground = nullptr;
    bool clickActivates = false; // WS_EX_NOACTIVATE temporarily lifted -- see SetHudClickActivates
    bool manualPosition = false;
    bool manualWidth = false;
    int manualItemWidth = 0; // the user's chosen per-item width, independent of
                              // how many items are currently shown -- state->width (the whole strip) is
                              // re-derived from this every time entries.size() changes, so item count
                              // never changes how wide each item looks (see RebuildItemRects)
    enum DragMode { DragNone, DragMove, DragResizeLeft, DragResizeRight, DragReorder } dragMode = DragNone;
    POINT dragStart = {0, 0};
    RECT dragStartRect = {0, 0, 0, 0};
    std::vector<std::wstring> manualOrder; // aliasKeys in display order, as last dragged into place or
                                            // last synced -- loaded from, and saved back to, hub_items.ini
                                            // (see hub_items.h), so the hub looks the same after a restart
    int pendingDragIndex = -1;   // item index under the cursor at WM_LBUTTONDOWN, before a plain-left-drag
                                  // has moved far enough to commit to DragReorder (vs. a plain click)
    int reorderIndex = -1;       // during DragReorder: dragged entry's current position in state->entries
    POINT reorderGrabOffset = {0, 0}; // cursor position relative to the dragged item's top-left at grab
                                       // time, so the floating item doesn't jump to be cursor-centered
    POINT reorderCursorClient = {0, 0}; // live cursor position (client coords) during DragReorder, used
                                        // to place the floating item
    HWND dragGhost = nullptr; // small always-on-top window, shown only during DragReorder, that renders
                              // the floating dragged item -- kept separate from the HUD's own window so
                              // it can move freely outside the HUD's bounds (see PaintDragGhost)
    std::wstring scenarioKey; // current monitor scenario (see monitor_scenario.h) -- tracked so a
                              // WM_DISPLAYCHANGE can tell whether the active monitor set actually
                              // changed, and so a completed drag knows which scenario to save under
    HWND editControl = nullptr; // non-null while editing an alias (see BeginAliasEditBox)
    HFONT editFont = nullptr;
    std::wstring editAliasKey;      // the key that alias edit sets
    int editIndex = -1;             // the hub item being edited, -1 for a favourite
    std::wstring editFavouritePath; // the favourite or recent folder being edited, empty for a hub item
    // The note popover (see ShowNoteEditor). Only one is open at a time, for
    // the project in noteKey; unlike editControl above it doesn't suppress
    // syncs, since it sits above the band rather than over the hub itself,
    // so the hub keeps working while a note is open.
    HWND noteWindow = nullptr;
    HWND noteEdit = nullptr;
    bool noteRich = false; // the text box is a Rich Edit (links detected and clickable), not a plain EDIT
    HFONT noteFont = nullptr;
    std::wstring noteKey;       // alias key whose note the popover is editing (see project_note.h)
    std::wstring noteSavedText; // what was last written for noteKey, so autosave skips no-op writes and
                                 // a failed write stays visibly unsaved until it succeeds
    std::wstring noteText;      // the box's text as of the last change seen, i.e. what the next edit replaces
    // Earlier versions of this note, oldest first, held only while the
    // popover is open -- what the Undo button steps back through. Entry 0 is
    // always the note as it was when the popover opened, so however much is
    // typed afterwards there is still a way back to it (see RecordNoteRevision).
    std::vector<std::wstring> noteHistory;
    ULONGLONG noteRevisionTick = 0;  // when the newest entry was recorded, for coalescing
    bool noteSuppressChange = false; // set while the text is being replaced in code, so the EN_CHANGE
                                      // that follows isn't recorded as the user's own edit
    int noteWidth = 0, noteHeight = 0; // size the user last left the popover at -- also persisted, see
                                        // SaveNotePopoverSize, so it survives a restart
    bool contextMenuOpen = false; // true for the duration of TrackPopupMenu's modal loop -- see
                                   // UpdateProjectListHud's guard for why this (and editControl)
                                   // needs to suppress resyncs while set
    bool pulseTimerActive = false; // mirrors whether kClaudePulseTimerId is currently running
    bool docked = false; // registered as a bottom-edge AppBar, i.e. the hub is on -- see SetProjectListHudDocked
    int dockBandHeight = 0;
    RECT dockRect = {}; // the reserved band (screen coords) the shell granted, valid while docked. Spans
                        // the whole monitor width; the HUD itself sits somewhere inside it.
    bool fullscreenAppOpen = false; // the shell reported a fullscreen app (ABN_FULLSCREENAPP),
                                     // so the HUD stays hidden instead of painting over it
    bool matchTaskbar = false; // paint the rest of the band like the taskbar (see backdrop)
    HWND backdrop = nullptr;   // fills the band behind the HUD -- see taskbar_backdrop.h
    bool visibleBeforeFullscreen = false; // whether to bring the HUD back once that fullscreen app closes --
                                           // it may have been hidden for its own reasons (no windows, etc.)
    bool appBarFailureLogged = false; // see SetProjectListHudDocked -- retried every sync, warned about once
};

static int ClampInt(int value, int minValue, int maxValue) {
    return std::max(minValue, std::min(value, maxValue));
}

// The fixed square buttons after the last entry, in display order. Only
// shown while style.showNewWindowButton is set.
enum HudActionButton { HudActionNewWindow = 0, HudActionMinimizeAll = 1, HudActionCloseAll = 2 };

// Minimize-all / close-all are temporarily hidden -- flip this back on to
// show them again; everything else about them is still wired up.
static const bool kShowBulkWindowButtons = false;

// How many of the HudActionButton squares are shown: none with the buttons
// off, just the new-window one with no windows open (nothing to minimize or
// close -- the hub is then only what opens a window again), else all three.
static int ActionButtonCount(const ProjectListHudState* state) {
    if (!state->showNewWindowButton) return 0;
    return (state->entries.empty() || !kShowBulkWindowButtons) ? 1 : 3;
}

// Width of the action buttons laid out side by side, gaps between them.
static int ActionButtonsRowWidth(const ProjectListHudState* state) {
    int count = ActionButtonCount(state);
    return count > 0 ? count * state->rowHeight + (count - 1) * kProjectListGap : 0;
}

static int UsageRingGroupWidth(const ProjectListHudState* state, const ProjectListHudUsageRing& ring) {
    return 2 * kUsageRingPad + (ring.showProfileIcon ? kProfileIconSize + kUsageRingBadgeGap : 0) + state->rowHeight;
}

static int UsageRingsRowWidth(const ProjectListHudState* state) {
    int width = 0;
    for (const ProjectListHudUsageRing& ring : state->usageRings) width += UsageRingGroupWidth(state, ring);
    return width + (state->usageRings.empty() ? 0 : ((int)state->usageRings.size() - 1) * kUsageRingGap);
}

// Space the action buttons take at the end of the strip,
// including the gap separating them from the last entry.
static int ActionButtonsReserve(const ProjectListHudState* state) {
    return ActionButtonCount(state) > 0 ? ActionButtonsRowWidth(state) + kProjectListGap : 0;
}

// The right edge the HUD itself can reach: the band's, less the usage rings'
// strip at its right end and a gap before it.
static int HudRightLimit(const ProjectListHudState* state) {
    int rings = UsageRingsRowWidth(state);
    return (int)state->dockRect.right - (rings > 0 ? rings + kProjectListGap : 0);
}

// The HudActionButton a hover/hit index refers to (see ProjectListHitTest),
// or -1 if it's an entry or no hit at all.
static int ActionButtonForIndex(const ProjectListHudState* state, int index) {
    int k = index - (int)state->entries.size();
    return (k >= 0 && k < ActionButtonCount(state)) ? k : -1;
}

// Returns an entry index for a hit within state->itemRects, or the sentinel
// state->entries.size() + k for a hit on action button k (see
// actionButtonRects' comment), or -1 for no hit.
static int ProjectListHitTest(const ProjectListHudState* state, int x, int y) {
    if (!state || x < 0 || x >= state->width || y < 0 || y >= state->height) return -1;
    for (size_t i = 0; i < state->itemRects.size(); i++) {
        const RECT& r = state->itemRects[i];
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return (int)i;
    }
    for (int k = 0; k < ActionButtonCount(state); k++) {
        const RECT& r = state->actionButtonRects[k];
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return (int)state->entries.size() + k;
    }
    return -1;
}

// Like ProjectListHitTest, but for choosing a reorder-drop target during an
// active drag: ignores the vertical coordinate entirely (how far above or
// below the strip the ghost has been dragged) and maps purely by position
// along the strip, clamped to the first/last
// slot past either end. This lets a middle slot still be targeted while
// dragging far outside the strip's bounds, not just the two end slots.
static int ProjectListDragCandidate(const ProjectListHudState* state, int x) {
    if (!state || state->itemRects.empty()) return -1;
    if (x < state->itemRects.front().left) return 0;
    for (size_t i = 0; i < state->itemRects.size(); i++) {
        if (x < state->itemRects[i].right) return (int)i;
    }
    return (int)state->itemRects.size() - 1;
}

// True if `entry`'s folder is a saved favourite, whatever profile its window
// runs (see favourites.h) -- shown as the star marker only; it has no
// effect on the item's position.
static bool EntryIsFavourite(const ProjectListHudEntry& entry) {
    return !entry.path.empty() && IsFavourite(entry.path);
}

static bool IsProjectListResizeEdge(const ProjectListHudState* state, int x) {
    return state && state->width > 0 && (x < kProjectListEdgeGrip || x >= state->width - kProjectListEdgeGrip);
}

static ProjectListHudState::DragMode ProjectListDragModeForPoint(const ProjectListHudState* state, int x) {
    if (!state) return ProjectListHudState::DragNone;
    if (x < kProjectListEdgeGrip) return ProjectListHudState::DragResizeLeft;
    if (x >= state->width - kProjectListEdgeGrip) return ProjectListHudState::DragResizeRight;
    return ProjectListHudState::DragMove;
}

// Divides state->width evenly across items, same width for every one
// regardless of label length (long labels just ellipsize). Cheap (no
// GDI/text-measurement calls), so it's safe to call on every mouse-move
// frame of an interactive resize-drag.
static void RebuildItemRects(ProjectListHudState* state) {
    size_t n = state->entries.size();
    state->itemRects.assign(n, RECT{});

    int itemsWidth = state->width - ActionButtonsReserve(state);

    if (n > 0) {
        int itemWidth = std::max(1, (itemsWidth - (int)(n - 1) * kProjectListGap) / (int)n);
        int x = 0;
        for (size_t i = 0; i < n; i++) {
            state->itemRects[i] = {x, 0, x + itemWidth, state->rowHeight};
            x += itemWidth + kProjectListGap;
        }
    }

    int size = state->rowHeight;
    int x = state->width - ActionButtonsRowWidth(state);
    for (int k = 0; k < ActionButtonCount(state); k++) {
        state->actionButtonRects[k] = {x, 0, x + size, size};
        x += size + kProjectListGap;
    }
    state->usageRingRects.clear();
    x = 0;
    for (const ProjectListHudUsageRing& ring : state->usageRings) {
        int w = UsageRingGroupWidth(state, ring);
        state->usageRingRects.push_back({x, 0, x + w, size});
        x += w + kUsageRingGap;
    }
}

// Move/resize is Ctrl+left-click-drag (plain right-click is the context
// menu instead -- see WM_RBUTTONUP), so the move/resize cursor hints only
// show while Ctrl is actually held; otherwise items just look clickable.
static LPCWSTR ProjectListCursorForPoint(const ProjectListHudState* state, int x, int y) {
    if (state && (state->dragMode == ProjectListHudState::DragResizeLeft ||
                  state->dragMode == ProjectListHudState::DragResizeRight)) {
        return IDC_SIZEWE;
    }
    if (state && state->dragMode == ProjectListHudState::DragMove) return IDC_SIZEALL;
    bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrlDown) return IsProjectListResizeEdge(state, x) ? IDC_SIZEWE : IDC_SIZEALL;
    return ProjectListHitTest(state, x, y) >= 0 ? IDC_HAND : IDC_ARROW;
}

static void RenderProjectListHud(HWND hud, ProjectListHudState* state);
static void SyncUsageStrip(HWND hud, ProjectListHudState* state);
static void PaintDragGhost(ProjectListHudState* state);
static void MoveDragGhost(ProjectListHudState* state);
static void SyncItemTooltip(HWND hud, ProjectListHudState* state, bool afterDelay = false);

// True if a visible window sits in front of the HUD in z-order and
// overlaps it. The HUD is topmost, so only another topmost window can --
// ordinary windows, maximized or not, are always behind it.
static bool IsHudCovered(HWND hud, const ProjectListHudState* state) {
    RECT hudRect = {state->x, state->y, state->x + state->width, state->y + state->height};
    for (HWND w = GetWindow(hud, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
        if (w == state->dragGhost || w == state->editControl || !IsWindowVisible(w)) continue;
        // Visible-but-cloaked: suspended UWP apps, windows on other virtual
        // desktops -- present in the z-order, not on screen.
        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked) continue;
        RECT r, overlap;
        if (GetWindowRect(w, &r) && IntersectRect(&overlap, &hudRect, &r)) return true;
    }
    return false;
}

// Brings the backdrop (when `withBackdrop`) and then the HUD to the front
// of the topmost band -- the backdrop directly behind the HUD, both in
// front of everything else, the way the taskbar sits in front of every
// ordinary window. One DeferWindowPos batch, which Windows applies as a
// unit, so there's never a moment with the backdrop in front of the HUD
// (a visible blink, when these were separate calls).
static void RaiseBandWindows(HWND hud, ProjectListHudState* state, bool withBackdrop) {
    const UINT flags = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE;
    // The rings' strip goes along, in front of the backdrop too.
    bool strip = state->usageStrip && IsWindowVisible(state->usageStrip);
    HDWP batch = BeginDeferWindowPos((withBackdrop ? 2 : 1) + (strip ? 1 : 0));
    if (batch && withBackdrop) batch = DeferWindowPos(batch, state->backdrop, HWND_TOPMOST, 0, 0, 0, 0, flags);
    if (batch && strip) batch = DeferWindowPos(batch, state->usageStrip, HWND_TOPMOST, 0, 0, 0, 0, flags);
    if (batch) batch = DeferWindowPos(batch, hud, HWND_TOPMOST, 0, 0, 0, 0, flags | SWP_SHOWWINDOW);
    if (!batch || !EndDeferWindowPos(batch)) {
        if (withBackdrop) SetWindowPos(state->backdrop, HWND_TOPMOST, 0, 0, 0, 0, flags);
        if (strip) SetWindowPos(state->usageStrip, HWND_TOPMOST, 0, 0, 0, 0, flags);
        SetWindowPos(hud, HWND_TOPMOST, 0, 0, 0, 0, flags | SWP_SHOWWINDOW);
    }
    // Re-asserting HWND_TOPMOST has been seen not to move the HUD ahead of
    // some other window that went topmost more recently (e.g. briefly, when
    // another app's own window is maximized) -- toggling through
    // HWND_NOTOPMOST forces a real re-insertion at the front. Only as a
    // fallback: the toggle briefly drops the HUD behind the backdrop, which
    // is harmless here only because the HUD is covered anyway.
    if (IsHudCovered(hud, state)) {
        LogDiag(L"hud: still covered after raise -- toggling through HWND_NOTOPMOST");
        SetWindowPos(hud, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
        SetWindowPos(hud, HWND_TOPMOST, 0, 0, 0, 0, flags);
    }
}

static void PositionProjectListHud(HWND hud, ProjectListHudState* state) {
    if (!state) return;
    if (state->docked && state->fullscreenAppOpen) {
        ShowWindow(hud, SW_HIDE);
        SyncUsageStrip(hud, state);
        return;
    }
    bool wasVisible = IsWindowVisible(hud) != FALSE;
    SetWindowPos(hud, nullptr, state->x, state->y, state->width, state->height, SWP_NOACTIVATE | SWP_NOZORDER);
    // Only touch the z-order when it's actually wrong: this runs on every
    // sync and every frame of a drag.
    bool backdrop = state->docked && IsWindowVisible(state->backdrop);
    bool backdropDemoted = backdrop && !(GetWindowLongPtrW(state->backdrop, GWL_EXSTYLE) & WS_EX_TOPMOST);
    if (!wasVisible || backdropDemoted || IsHudCovered(hud, state)) RaiseBandWindows(hud, state, backdrop);
    SyncUsageStrip(hud, state);
}

// Re-checks the current monitor scenario against state->scenarioKey and, if
// it changed, applies whatever placement was last saved for the new one --
// or drops back to auto-placement if this scenario has never been seen
// before, letting the next regular UpdateProjectListHud recompute the
// default position/width. Called once at HUD creation (so the very first
// sync already uses a remembered placement, if any) and on every
// WM_DISPLAYCHANGE. Returns true if the scenario actually changed.
//
// The saved "width" means *per-item* width, not the whole strip's, so
// restoring it doesn't depend on how many windows happen to be tracked at
// that moment (see manualItemWidth's comment). Saved under the scenario key
// plus "|docked": the suffix dates from when the hub also had a free-floating
// mode with placements of its own, and is kept so existing ones still load.
static std::wstring PlacementKey(const ProjectListHudState* state) {
    return state->scenarioKey + L"|docked";
}

static void LoadPlacementForCurrentKey(ProjectListHudState* state) {
    SavedHudPlacement saved = LoadHudPlacement(PlacementKey(state));
    state->manualPosition = saved.found;
    state->manualWidth = saved.found;
    if (saved.found) {
        state->x = saved.x;
        state->manualItemWidth = std::max(1, saved.width);
        size_t n = state->entries.size();
        state->width = (n > 0 ? (int)n * state->manualItemWidth + (int)(n - 1) * kProjectListGap
                               : state->manualItemWidth) +
                       ActionButtonsReserve(state);
    }
}

static bool ApplyScenarioForCurrentMonitors(ProjectListHudState* state) {
    std::wstring key = GetMonitorScenarioKey();
    if (!state || key == state->scenarioKey) return false;
    state->scenarioKey = key;
    LoadPlacementForCurrentKey(state);
    return true;
}

// Fits state->x/y/width into the reserved band, left of the usage rings'
// strip (see HudRightLimit): y is pinned to the band's bottom (the HUD can
// only slide sideways), the width is capped at what's left of the band, and
// x is either the remembered one clamped into it or, if never placed by
// hand, the band's left edge. Placements are per monitor scenario, so
// plugging in a monitor lands on a scenario that has never been placed;
// starting from the left keeps the hub where the taskbar's own items begin
// rather than throwing it across the screen.
static void FitIntoDock(ProjectListHudState* state) {
    const RECT& d = state->dockRect;
    int right = HudRightLimit(state);
    state->width = std::max(1, std::min(state->width, right - (int)d.left));
    state->x = state->manualPosition ? ClampInt(state->x, d.left, right - state->width) : (int)d.left;
    state->y = d.bottom - state->height; // on the taskbar side, clear of the backdrop's border row
}

// Shown exactly while the band is reserved, enabled, and not yielding to a
// fullscreen app. Showing it resamples the taskbar, so every caller that
// may have changed the band (or the taskbar) gets a fresh sample.
static void SyncBackdrop(HWND hud, ProjectListHudState* state) {
    if (state->docked && state->matchTaskbar && !state->fullscreenAppOpen) {
        ShowTaskbarBackdrop(state->backdrop, state->dockRect);
        if (IsWindowVisible(hud)) RaiseBandWindows(hud, state, true);
        else SetWindowPos(state->backdrop, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
    } else {
        HideTaskbarBackdrop(state->backdrop);
    }
}

// Asks the shell for a band of dockBandHeight at the bottom of the primary
// monitor and reserves it -- the shell stacks it against the taskbar when
// the taskbar is on that same edge, so the band lands directly above it,
// and shrinks the work area so maximized windows stop above the band. The
// QUERYPOS/re-apply-height/SETPOS sequence is the documented one: QUERYPOS
// may move either edge of the proposed rect out of the taskbar's way, so
// the height is reapplied from the (adjusted) bottom before committing.
static void RefreshDockRect(HWND hud, ProjectListHudState* state) {
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    APPBARDATA abd = {};
    abd.cbSize = sizeof(abd);
    abd.hWnd = hud;
    abd.uEdge = ABE_BOTTOM;
    abd.rc = mi.rcMonitor;
    abd.rc.top = abd.rc.bottom - state->dockBandHeight;
    SHAppBarMessage(ABM_QUERYPOS, &abd);
    abd.rc.top = abd.rc.bottom - state->dockBandHeight;
    SHAppBarMessage(ABM_SETPOS, &abd);
    state->dockRect = abd.rc;
    Log(L"hud: docked band=(%ld,%ld)-(%ld,%ld)", abd.rc.left, abd.rc.top, abd.rc.right, abd.rc.bottom);
    SyncBackdrop(hud, state);
}

// Re-lays-out an already-populated HUD after the band itself moved (taskbar
// moved/resized, display change) -- without waiting for the next regular
// UpdateProjectListHud, which only runs when something about the tracked
// windows changes.
static void RelayoutDocked(HWND hud, ProjectListHudState* state) {
    if (!state->docked || state->entries.empty()) return;
    FitIntoDock(state);
    RebuildItemRects(state);
    if (IsWindowVisible(hud)) {
        RenderProjectListHud(hud, state);
        PositionProjectListHud(hud, state);
    }
}

static bool RegisterAppBar(HWND hud) {
    APPBARDATA abd = {};
    abd.cbSize = sizeof(abd);
    abd.hWnd = hud;
    abd.uCallbackMessage = kAppBarCallbackMsg;
    return SHAppBarMessage(ABM_NEW, &abd) != 0;
}

static void UnregisterAppBar(HWND hud) {
    APPBARDATA abd = {};
    abd.cbSize = sizeof(abd);
    abd.hWnd = hud;
    SHAppBarMessage(ABM_REMOVE, &abd);
}

// True while one of the shell's own flyouts holds the foreground -- the
// taskbar thumbnail list that clicking a grouped taskbar button opens
// (several VS Code windows -> one grouped button -> this flyout), or the
// Quick Settings panel (network/volume/battery icons), both of which are
// exactly the moment someone reaches for this HUD instead of picking a
// thumbnail or dismissing the panel.
//
// While either is up, *no* SetForegroundWindow aimed at another window is
// granted, from anyone. Measured with a stand-in for this HUD against a
// throwaway target window: refused with a plain request, after a dummy
// SendInput, via SwitchToThisWindow, after an injected Alt tap, after an
// injected Escape (which does not even close it), and after minimize +
// restore -- and still refused when this process had been made the
// foreground one by AttachThreadInput. The same stand-in with the flyout
// closed was granted every time. The flyout gives the foreground back only
// when it is itself deactivated, and a WS_EX_NOACTIVATE click never
// deactivates anything -- see SetHudClickActivates for the way out.
// ControlCenterWindow (Quick Settings) was added after logs showed the same
// refused-request/flashing-taskbar-button symptom with it in the foreground.
//
// The shell's CoreWindow panels -- Search and Start (SearchHost.exe, and
// StartMenuExperienceHost.exe on builds where Start lives there) and the
// Notification Center (ShellExperienceHost.exe) -- were added the same way:
// four refused HUD clicks in a row with Search in the foreground. Measured
// with the stand-in: Search and Notification Center each refused every plain
// request and granted every one with SetHudClickActivates. The class alone
// is not enough -- packaged apps use it too -- so the owning process decides.
static bool ForegroundIsTaskbarFlyout() {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg)) return false; // Alt+Tab's switcher shares the class but is invisible
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);
    if (wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 || wcscmp(cls, L"ControlCenterWindow") == 0) return true;
    if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return false;
    std::wstring exe;
    if (!GetProcessImageName(fg, exe)) return false;
    return _wcsicmp(exe.c_str(), L"SearchHost.exe") == 0 || _wcsicmp(exe.c_str(), L"StartMenuExperienceHost.exe") == 0 ||
           _wcsicmp(exe.c_str(), L"ShellExperienceHost.exe") == 0;
}

// The HUD is WS_EX_NOACTIVATE so that using it never takes focus away from
// the editor. That is also why a HUD click cannot get past a taskbar flyout
// (see ForegroundIsTaskbarFlyout): only a *system* activation deactivates
// the flyout, and a no-activate window never causes one.
//
// So while a flyout holds the foreground and the cursor is over the HUD, the
// style is lifted: the click then activates the HUD the ordinary way, which
// dismisses the flyout and makes this process the foreground one, and the
// item's activation that follows on button-up is granted. Measured with the
// same stand-in: 5 of 5 granted, the target foreground immediately, where
// every attempt without this was refused. Put back as soon as the cursor
// leaves or the flyout is gone, so everyday clicks stay exactly as before.
static void SetHudClickActivates(HWND hud, ProjectListHudState* state, bool activates) {
    if (!state || state->clickActivates == activates) return;
    LONG_PTR ex = GetWindowLongPtrW(hud, GWL_EXSTYLE);
    SetWindowLongPtrW(hud, GWL_EXSTYLE, activates ? (ex & ~WS_EX_NOACTIVATE) : (ex | WS_EX_NOACTIVATE));
    state->clickActivates = activates;
    // Logged because the HUD then shows up in the trace as a foreground
    // change with no request of ours behind it (source=external), which is
    // otherwise unexplained.
    Log(L"hud: %ls", activates ? L"taskbar flyout holds the foreground -- a click on the HUD will activate the "
                                 L"HUD itself to dismiss it, so the item's activation can be granted"
                               : L"back to no-activate clicks");
}

// `reason` is a short stable tag naming the gesture that got here (see
// focus_trace.h) -- hover and click both land in this one function, and
// telling them apart in the log is the difference between "the user clicked
// three items" and "one mouse sweep asked to activate every item it
// crossed", which look identical otherwise.
static void ActivateProjectListItem(ProjectListHudState* state, int index, const wchar_t* reason) {
    if (!state || index < 0 || index >= (int)state->entries.size()) return;
    HWND target = state->entries[index].target;
    if (!target || !IsWindow(target)) return;

    if (!state->hoverFocusActive) {
        state->previousForeground = GetForegroundWindow();
        state->hoverFocusActive = true;
    }

    // Logged for every activation, not just the minimized ones: when the
    // focus request that follows is refused, the trace otherwise identifies
    // the target by hwnd alone, and which *item* was clicked then can't be
    // recovered from the log at all.
    bool minimized = IsIconic(target) != 0;
    Log(L"hud activate reason=[%ls] index=%d label=[%ls]%ls", reason, index,
        state->entries[index].label.c_str(), minimized ? L" -- restoring minimized target first" : L"");
    RequestForegroundRestoringIfMinimized(target, FocusTargetKind::ExternalWindow, reason);
}

// The running VS Code window the CLI shim is derived from (see
// vscode_cli.h's ResolveVSCodeCliShim) -- null once every window is closed,
// which that resolver falls back from.
static HWND AnyTrackedWindow(const ProjectListHudState* state) {
    if (!state || state->entries.empty()) return nullptr;
    return state->entries.front().target;
}

// Minimizes every tracked VS Code window -- the hub's minimize-all button.
// ShowWindowAsync so one hung window can't stall the HUD's own thread.
static void MinimizeAllVSCodeWindows(const ProjectListHudState* state) {
    int count = 0;
    for (const ProjectListHudEntry& e : state->entries) {
        if (!e.target || !IsWindow(e.target) || IsIconic(e.target)) continue;
        ShowWindowAsync(e.target, SW_MINIMIZE);
        count++;
    }
    Log(L"hud minimize-all: minimized %d of %d window(s)", count, (int)state->entries.size());
}

// Asks every tracked VS Code window to close -- the hub's close-all button.
// Confirms first (see ConfirmAndCloseVSCodeWindows), since it sits right
// next to the other buttons and a stray click would otherwise tear down the
// whole session.
static void CloseAllVSCodeWindows(HWND hud, ProjectListHudState* state) {
    // Snapshot first: a resync while the confirmation is up would replace
    // state->entries -- suppressed below, but the targets are all we need.
    std::vector<HWND> targets;
    for (const ProjectListHudEntry& e : state->entries) targets.push_back(e.target);
    // Same resync guard as the context menus (see UpdateProjectListHud):
    // the message box runs its own modal loop.
    state->contextMenuOpen = true;
    ConfirmAndCloseVSCodeWindows(hud, targets, L"hud");
    state->contextMenuOpen = false;
}

static void EndProjectListHoverFocus(ProjectListHudState* state, bool restorePrevious) {
    if (!state || !state->hoverFocusActive) return;
    HWND previous = state->previousForeground;
    state->hoverFocusActive = false;
    state->previousForeground = nullptr;

    if (restorePrevious && previous && IsWindow(previous)) {
        RequestForegroundRestoringIfMinimized(previous, FocusTargetKind::ExternalWindow,
                                              L"hud-hover-restore-previous");
    }
}

static std::wstring TrimWhitespace(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Sets (or, with an empty `alias`, clears) the alias for a favourite not
// necessarily open, and records the resulting label on the favourite right
// away rather than waiting for its folder to be seen open. A hub item for
// the same key picks the alias up on its next sync (see tracking.cpp).
static void SetFavouriteAlias(const std::wstring& path, const std::wstring& aliasKey, const std::wstring& alias) {
    SetAlias(aliasKey, alias);
    RefreshFavouriteLabel(path, alias.empty() ? aliasKey : alias, aliasKey);
}

// Ends the in-progress alias edit (if any): on commit, saves the trimmed
// text as the new alias for editAliasKey (an empty result removes the
// alias, reverting to the raw label) and updates the edited hub item's or
// favourite's displayed text immediately. Guarding on editControl up front,
// and clearing it *before* DestroyWindow, makes this safe to call
// re-entrantly -- DestroyWindow on a focused window synchronously fires
// WM_KILLFOCUS, which would otherwise call back into this function while
// it's still unwinding.
static void EndAliasEdit(HWND hud, ProjectListHudState* state, bool commit) {
    if (!state || !state->editControl) return;
    int index = state->editIndex;
    std::wstring aliasKey = state->editAliasKey;
    std::wstring favouritePath = state->editFavouritePath;
    HWND edit = state->editControl;
    HFONT font = state->editFont;
    state->editIndex = -1;
    state->editAliasKey.clear();
    state->editFavouritePath.clear();
    state->editControl = nullptr;
    state->editFont = nullptr;

    if (commit) {
        wchar_t buf[256] = {};
        GetWindowTextW(edit, buf, 255);
        std::wstring newAlias = TrimWhitespace(buf);
        if (!favouritePath.empty()) {
            SetFavouriteAlias(favouritePath, aliasKey, newAlias);
            Log(L"favourites: alias for [%ls] set to [%ls]", aliasKey.c_str(), newAlias.c_str());
        } else if (index >= 0 && index < (int)state->entries.size() && state->entries[index].aliasKey == aliasKey) {
            SetAlias(aliasKey, newAlias);
            state->entries[index].label = newAlias.empty() ? state->entries[index].rawLabel : newAlias;
        }
    }

    DestroyWindow(edit);
    if (font) DeleteObject(font);
    RenderProjectListHud(hud, state);
}

// Classic (pre-comctl32-subclassing) WNDPROC swap for the alias EDIT
// control -- the original proc is stashed in the edit control's own
// GWLP_USERDATA (distinct from the HUD window's GWLP_USERDATA, which holds
// ProjectListHudState). Catches Enter/Escape to commit/cancel, and
// focus-loss (e.g. clicking elsewhere) to commit.
static LRESULT CALLBACK AliasEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC origProc = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if ((msg == WM_KEYDOWN && (wParam == VK_RETURN || wParam == VK_ESCAPE)) || msg == WM_KILLFOCUS) {
        HWND hud = GetParent(hwnd);
        ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA);
        EndAliasEdit(hud, state, msg != WM_KEYDOWN || wParam == VK_RETURN);
        return 0; // control is destroyed by EndAliasEdit -- do not forward to origProc
    }
    return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
}

// Opens a text box at `screenRect` (prefilled with `text`) so the user can
// type a new alias for `aliasKey` -- Enter/focus-loss commits, Escape
// cancels. See EndAliasEdit for how the result is applied to hub item
// `index` or, when `favouritePath` is set, that favourite.
//
// The edit box is a genuine top-level window OWNED by (not a WS_CHILD of)
// the HUD, positioned in screen coordinates -- not a child window in HUD
// client coordinates. A WS_CHILD control does not reliably
// repaint on top of a parent that paints itself via UpdateLayeredWindow
// (as the HUD does, for its per-pixel-alpha chips): it still receives
// keyboard input, but typed characters don't visibly appear until
// something else forces a full repaint of that screen region. An owned
// top-level window composites normally regardless, sidestepping that
// entirely. GetParent() on an owned popup still returns the owner, so
// AliasEditSubclassProc's lookup of the HUD's state is unaffected.
static void BeginAliasEditBox(HWND hud, ProjectListHudState* state, const RECT& screenRect, const std::wstring& text,
                              const std::wstring& aliasKey, int index, const std::wstring& favouritePath) {
    EndAliasEdit(hud, state, false); // defensive: cancel any stray edit already in progress

    HWND edit = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"EDIT", text.c_str(),
                                 WS_POPUP | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
                                 screenRect.left, screenRect.top, screenRect.right - screenRect.left,
                                 screenRect.bottom - screenRect.top,
                                 hud, nullptr, (HINSTANCE)GetWindowLongPtrW(hud, GWLP_HINSTANCE), nullptr);
    if (!edit) return;

    HFONT font = CreateHudFont(state->fontSize, FW_SEMIBOLD);
    SendMessageW(edit, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageW(edit, EM_SETSEL, 0, -1);

    WNDPROC origProc = (WNDPROC)SetWindowLongPtrW(edit, GWLP_WNDPROC, (LONG_PTR)AliasEditSubclassProc);
    SetWindowLongPtrW(edit, GWLP_USERDATA, (LONG_PTR)origProc);
    RequestForeground(edit, FocusTargetKind::OwnUi, L"alias-edit-box");
    SetFocus(edit);

    state->editControl = edit;
    state->editFont = font;
    state->editAliasKey = aliasKey;
    state->editIndex = index;
    state->editFavouritePath = favouritePath;
}

// Turns `anchor` (screen coords -- the hub item itself, or the window's own
// border label chip when the menu came from there) into an inline alias
// text box for `entry` (see BeginAliasEditBox). `index` is that entry's hub
// item, or -1 when it has none, which only costs the immediate redraw of
// the hub's own copy of the text (see EndAliasEdit) -- the alias itself is
// saved either way and the next sync picks it up.
static void BeginAliasEdit(HWND hud, ProjectListHudState* state, int index, const ProjectListHudEntry& entry,
                           const RECT& anchor) {
    if (!state) return;
    BeginAliasEditBox(hud, state, anchor, entry.label, entry.aliasKey, index, L"");
}

// Opens an alias text box for favourite `path` (which may not be open as a
// hub item), just above the "+" button whose menu it was picked from, as
// wide as a hub item.
static void BeginFavouriteAliasEdit(HWND hud, ProjectListHudState* state, const std::wstring& path,
                                    const std::wstring& label, const std::wstring& aliasKey) {
    const RECT& button = state->actionButtonRects[HudActionNewWindow];
    int width = state->itemRects.empty() ? 0 : (int)(state->itemRects[0].right - state->itemRects[0].left);
    width = std::max(width, state->fontSize * 16);
    int height = std::max((int)(button.bottom - button.top), state->rowHeight);
    int right = state->x + button.right;
    int bottom = state->y + button.top - 4;
    RECT screenRect = {std::max(state->x, right - width), bottom - height, 0, bottom};
    screenRect.right = screenRect.left + width;
    BeginAliasEditBox(hud, state, screenRect, label, aliasKey, -1, path);
}

// Clears whatever alias is set for `entry`, reverting its displayed text
// back to the raw label -- the same end result as BeginAliasEdit followed
// by committing an empty string, just without opening the edit box first.
// `index` is the entry's hub item, or -1 when it has none (see
// BeginAliasEdit).
static void ClearAlias(HWND hud, ProjectListHudState* state, int index, const ProjectListHudEntry& entry) {
    if (!state) return;
    SetAlias(entry.aliasKey, L"");
    if (index >= 0 && index < (int)state->entries.size() && state->entries[index].aliasKey == entry.aliasKey)
        state->entries[index].label = state->entries[index].rawLabel;
    RenderProjectListHud(hud, state);
}

// Puts `path` on the clipboard as plain Unicode text. The clipboard takes
// ownership of the HGLOBAL only when SetClipboardData succeeds, so it's
// freed here on every other exit.
static void CopyPathToClipboard(HWND hud, const std::wstring& path) {
    size_t bytes = (path.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        Log(L"copy directory path: GlobalAlloc(%zu) failed, lastError=%lu", bytes, GetLastError());
        return;
    }
    void* dst = GlobalLock(mem);
    if (!dst) {
        Log(L"copy directory path: GlobalLock failed, lastError=%lu", GetLastError());
        GlobalFree(mem);
        return;
    }
    memcpy(dst, path.c_str(), bytes);
    GlobalUnlock(mem);

    if (!OpenClipboard(hud)) {
        Log(L"copy directory path: OpenClipboard failed (held by another app?), lastError=%lu", GetLastError());
        GlobalFree(mem);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, mem)) {
        Log(L"copy directory path: SetClipboardData failed, lastError=%lu", GetLastError());
        GlobalFree(mem);
    }
    CloseClipboard();
}

// Opens a File Explorer window showing the contents of `path`. Checked for
// existence first because explorer.exe, handed a folder that no longer
// exists (e.g. a worktree deleted while its window stayed open), silently
// opens its default Home view instead of reporting anything.
static void OpenPathInExplorer(const std::wstring& path) {
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        Log(L"open directory in explorer: [%ls] is not an existing directory", path.c_str());
        return;
    }
    std::wstring params = L"\"" + path + L"\"";
    HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)result <= 32) {
        Log(L"ShellExecuteW(open directory in explorer) failed for %ls, code=%Id", path.c_str(), (INT_PTR)result);
    }
}

// Puts configured assistant profile `profile`'s icon (see ShowsProfileIcon)
// on the item last appended to `m`.
static void SetProfileMenuIcon(HMENU m, const std::wstring& profile) {
    MENUITEMINFOW mii = {sizeof(mii)};
    mii.fMask = MIIM_BITMAP;
    mii.hbmpItem = GetProfileMenuBitmap(profile);
    if (mii.hbmpItem) SetMenuItemInfoW(m, GetMenuItemCount(m) - 1, TRUE, &mii);
}

// Appends a configured assistant profile to `m` as item
// `id`, with its icon.
static void AppendProfileMenuItem(HMENU m, UINT id, const std::wstring& profile) {
    AppendMenuW(m, MF_STRING, id, ProfileMenuText(profile).c_str());
    SetProfileMenuIcon(m, profile);
}

// The same, except the profile expands to `sub` on hover instead of carrying
// a command of its own -- for an account whose launch still needs a choice
// made underneath it (see AppendStartCliMenu).
static void AppendProfileSubmenu(HMENU m, HMENU sub, const std::wstring& profile) {
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sub, ProfileMenuText(profile).c_str());
    SetProfileMenuIcon(m, profile);
}

// Appends the AI CLI launch entry, named `text` (e.g. L"Start CLI",
// L"Open in CLI"), to `menu`: a submenu of the configured accounts whose
// provider has a CLI (`cliProfiles` -- see AiCliProfileIds), or, when there
// is no such account, a single plain item that runs the first provider's CLI
// on whatever account the environment selects -- the same shape "Start VS
// Code" takes with no accounts. Whether the CLI is installed is not checked
// here: an account is listed either way and a missing CLI reports itself in
// the terminal (see ai_cli.h). Command ids are `base + the account's index
// in cliProfiles`, and plain `base` for the account-less item.
// `separatorAfter` adds a trailing separator (for an entry that is its own
// group).
static void AppendCliMenu(HMENU menu, UINT base, const std::vector<std::wstring>& cliProfiles, const wchar_t* text,
                          bool grayed, bool separatorAfter) {
    if (cliProfiles.empty()) {
        AppendMenuW(menu, MF_STRING | (grayed ? MF_GRAYED : 0), base, text);
    } else if (grayed) {
        // Same as the other items while an entry is still loading: shown, so
        // the menu's shape doesn't shift as that data arrives, but unusable.
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, text);
    } else {
        HMENU cliMenu = CreatePopupMenu();
        for (size_t slot = 0; slot < cliProfiles.size(); slot++) {
            AppendProfileMenuItem(cliMenu, base + (UINT)slot, cliProfiles[slot]);
        }
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)cliMenu, text);
    }
    if (separatorAfter) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
}

// Asks for a folder with the shell's own folder picker, shown modally over
// `owner`. False means the user cancelled, or the dialog couldn't be put up
// at all -- either way nothing is launched, so the two aren't worth
// distinguishing to the caller; a real failure is logged.
static bool PickFolder(HWND owner, std::wstring& outFolder) {
    // The hub's thread doesn't otherwise use COM, so the apartment is
    // entered for the dialog and left again afterwards. RPC_E_CHANGED_MODE
    // means something already entered it in the other mode, which the dialog
    // is fine with -- but it isn't ours to uninitialize then.
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) {
        LogWarn(L"folder picker: CoInitializeEx failed, hr=0x%08lX", (unsigned long)init);
        return false;
    }
    bool picked = false;
    IFileOpenDialog* dialog = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(hr) && dialog) {
        DWORD options = 0;
        // FOS_FORCEFILESYSTEM keeps the result to something a working
        // directory can actually be set to: without it the picker also
        // offers virtual places (Libraries, a phone, Quick Access) that have
        // no filesystem path at all.
        if (SUCCEEDED(dialog->GetOptions(&options))) {
            dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dialog->SetTitle(L"Select Working Directory");
        hr = dialog->Show(owner);
        if (SUCCEEDED(hr)) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    outFolder = path;
                    CoTaskMemFree(path);
                    picked = true;
                }
                item->Release();
            }
        } else if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            LogWarn(L"folder picker: IFileOpenDialog::Show failed, hr=0x%08lX", (unsigned long)hr);
        }
        dialog->Release();
    } else {
        LogWarn(L"folder picker: CoCreateInstance(FileOpenDialog) failed, hr=0x%08lX", (unsigned long)hr);
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return picked;
}

// Appends the "+" button's "Start CLI" entry to `menu`. Unlike
// AppendCliMenu's launches, which have a project folder to run the session
// in, a fresh session has no project and so no folder either -- so every
// leaf here is that choice: the user profile folder (what this launch has
// always used -- see ai_cli.h) or one picked with the shell's folder dialog.
// Each account in `cliProfiles` therefore expands to those two, with the
// first account bolded as before; with no such account they sit directly
// under "Start CLI" and launch the first provider's CLI on whatever
// account the environment selects. Command ids are `base + the account's
// index in cliProfiles * stride` for the user profile folder and one past
// that for a picked folder, so `stride` must be at least 2.
static void AppendStartCliMenu(HMENU menu, UINT base, UINT stride, const std::vector<std::wstring>& cliProfiles) {
    auto appendChoices = [](HMENU m, UINT id) {
        AppendMenuW(m, MF_STRING, id, L"Use User Profile as Working Directory");
        AppendMenuW(m, MF_STRING, id + 1, L"Select Working Directory...");
        SetMenuDefaultItem(m, id, FALSE);
    };
    HMENU cliMenu = CreatePopupMenu();
    if (cliProfiles.empty()) {
        appendChoices(cliMenu, base);
    } else {
        for (size_t slot = 0; slot < cliProfiles.size(); slot++) {
            HMENU choices = CreatePopupMenu();
            appendChoices(choices, base + (UINT)slot * stride);
            AppendProfileSubmenu(cliMenu, choices, cliProfiles[slot]);
        }
        SetMenuDefaultItem(cliMenu, 0, TRUE); // by position: an account is a submenu now, so it has no id
    }
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)cliMenu, L"Start CLI");
}

// Loads Msftedit.dll once, which is what registers the Rich Edit 4.1 window
// class. Without it CreateWindowExW(MSFTEDIT_CLASS, ...) just fails, so the
// note popover falls back to a plain EDIT (no link detection).
static bool EnsureRichEditLoaded() {
    static bool tried = false, loaded = false;
    if (!tried) {
        tried = true;
        loaded = LoadLibraryW(L"Msftedit.dll") != nullptr;
        if (!loaded) LogWarn(L"hud note: Msftedit.dll wouldn't load, lastError=%lu -- links disabled", GetLastError());
    }
    return loaded;
}

// Line breaks, one way and the other. Rich Edit stores a break as a lone CR
// and a plain EDIT as CRLF; notes.ini holds LF (see project_note.h), and
// SaveNoteNow compares against noteSavedText, so everything outside the
// control works in LF and converts at the boundary. Without this a note
// would come back from a Rich Edit with its newlines changed, so every
// reopen would look modified and rewrite the file.
static std::wstring NewlinesToLf(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == L'\r') {
            if (i + 1 < text.size() && text[i + 1] == L'\n') i++;
            out += L'\n';
        } else {
            out += text[i];
        }
    }
    return out;
}

static std::wstring LfToCrLf(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size() + text.size() / 8);
    for (wchar_t c : text) {
        if (c == L'\n') out += L"\r\n";
        else if (c != L'\r') out += c;
    }
    return out;
}

// The full text of the note's text box, however long, normalized to LF into
// `out`. False means the text could not be read at all, which is NOT the same
// as the note being empty: a caller that treated a failed read as an empty
// note would save that over what the user actually typed. Every caller
// therefore has to check, and none may fall back to "".
//
// GetWindowTextLengthW is deliberately not used for the Rich Edit case: for a
// Rich Edit it is documented as an estimate that can come back *under* the
// real length, and sizing the buffer from it would truncate the note on save.
// EM_GETTEXTLENGTHEX with GTL_PRECISE|GTL_NUMCHARS gives the exact character
// count (a negative return is an error, not a length), and EM_GETTEXTEX fills
// a buffer of that size.
static bool NoteTextOf(HWND edit, bool rich, std::wstring& out) {
    out.clear();
    if (!edit) return false;
    if (rich) {
        GETTEXTLENGTHEX gtl = {};
        gtl.flags = GTL_PRECISE | GTL_NUMCHARS;
        gtl.codepage = 1200; // Unicode
        LONG len = (LONG)SendMessageW(edit, EM_GETTEXTLENGTHEX, (WPARAM)&gtl, 0);
        if (len < 0) return false;
        if (len == 0) return true;
        std::vector<wchar_t> buf((size_t)len + 1, L'\0');
        GETTEXTEX gt = {};
        gt.cb = (DWORD)((len + 1) * sizeof(wchar_t));
        gt.flags = GT_DEFAULT; // breaks come back as lone CRs, which NewlinesToLf folds
        gt.codepage = 1200;
        LONG got = (LONG)SendMessageW(edit, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)buf.data());
        if (got <= 0) return false; // len said there was text, so nothing copied is a failure
        out = NewlinesToLf(std::wstring(buf.data(), (size_t)got));
        return true;
    }
    int len = GetWindowTextLengthW(edit);
    if (len <= 0) return true; // a plain EDIT has no failure to distinguish here
    std::vector<wchar_t> buf((size_t)len + 1, L'\0');
    int got = GetWindowTextW(edit, buf.data(), len + 1);
    if (got <= 0) return false;
    out = NewlinesToLf(std::wstring(buf.data(), (size_t)got));
    return true;
}

// Opens a link clicked in a note. Only http/https go to the browser, plus a
// bare "www." host Rich Edit detected, which gets https:// put in front --
// everything else a URL detector might hand over (file:, and whatever
// scheme some other handler has claimed) is left alone rather than handed to
// ShellExecute, which would launch it. A note is the user's own text, but
// "open whatever this says" is still a bigger promise than this needs to
// make.
static void OpenNoteLink(const std::wstring& link) {
    std::wstring url = link;
    while (!url.empty() && (url.back() == L' ' || url.back() == L'\t' || url.back() == L'\r' || url.back() == L'\n')) {
        url.pop_back();
    }
    bool http = _wcsnicmp(url.c_str(), L"http://", 7) == 0 || _wcsnicmp(url.c_str(), L"https://", 8) == 0;
    if (!http && _wcsnicmp(url.c_str(), L"www.", 4) == 0) {
        url = L"https://" + url;
        http = true;
    }
    if (!http) {
        Log(L"hud note: ignored a non-web link [%ls]", link.c_str());
        return;
    }
    Log(L"hud note: opening [%ls]", url.c_str());
    HINSTANCE result = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)result <= 32) LogWarn(L"hud note: couldn't open [%ls], result=%lld", url.c_str(), (long long)(INT_PTR)result);
}

// The text a Rich Edit link notification covers (ENLINK::chrg), which is the
// URL itself -- the control works out where it starts and ends.
static std::wstring LinkTextInRange(HWND edit, CHARRANGE range) {
    if (range.cpMax <= range.cpMin) return std::wstring();
    size_t count = (size_t)(range.cpMax - range.cpMin);
    std::vector<wchar_t> buf(count + 1, L'\0');
    TEXTRANGEW tr = {};
    tr.chrg = range;
    tr.lpstrText = buf.data();
    SendMessageW(edit, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
    return std::wstring(buf.data());
}

// Greys the Undo button out when there is nothing to step back to.
static void SyncNoteUndoButton(ProjectListHudState* state) {
    if (!state || !state->noteWindow) return;
    HWND undo = GetDlgItem(state->noteWindow, kNoteUndoButtonId);
    if (undo) EnableWindow(undo, state->noteHistory.empty() ? FALSE : TRUE);
}

// Remembers `previous` as a version the user can get back to. Consecutive
// keystrokes fold into the entry already at the top rather than each adding
// one, so Undo steps back by a burst of typing instead of by a character;
// `force` (a template fill, an undo) always starts a new entry, since those
// are single deliberate acts that must be reversible on their own.
//
// When the history is full the *second* oldest entry goes, never the first:
// entry 0 is the note as it was when the popover opened, which is the one
// version worth keeping however long the session runs.
static void RecordNoteRevision(ProjectListHudState* state, const std::wstring& previous, bool force) {
    if (!state) return;
    ULONGLONG now = GetTickCount64();
    bool coalesce = !force && !state->noteHistory.empty() &&
                    now - state->noteRevisionTick < kNoteUndoCoalesceMs;
    state->noteRevisionTick = now;
    if (coalesce) return;
    if (!state->noteHistory.empty() && state->noteHistory.back() == previous) return;
    state->noteHistory.push_back(previous);
    if (state->noteHistory.size() > kNoteUndoDepth) {
        state->noteHistory.erase(state->noteHistory.begin() + 1);
    }
    SyncNoteUndoButton(state);
}

// Writes the note popover's current text for its project, unless nothing has
// changed since the last write. Called on the autosave timer, whenever the
// popover is deactivated, and when it closes. A failed write deliberately
// leaves noteSavedText alone, so the text still counts as unsaved and the
// next attempt (or the close path, which refuses to throw it away) retries.
static void SaveNoteNow(ProjectListHudState* state) {
    if (!state || !state->noteWindow || !state->noteEdit || state->noteKey.empty()) return;
    KillTimer(state->noteWindow, kNoteSaveTimerId);
    std::wstring text;
    if (!NoteTextOf(state->noteEdit, state->noteRich, text)) {
        // Reading failed, so there is nothing trustworthy to write. Saving
        // anything here would overwrite the note with whatever the failed
        // read produced.
        LogWarn(L"hud note: couldn't read the note box for [%ls] -- not saving over it", state->noteKey.c_str());
        return;
    }
    if (text == state->noteSavedText) return;
    if (!SaveProjectNote(state->noteKey, text)) {
        LogWarn(L"hud note: couldn't save the note for [%ls] -- keeping it unsaved and retrying",
                state->noteKey.c_str());
        return;
    }
    state->noteSavedText = text;
    state->noteText = text;
}

// Records the popover's current size as the one to reopen at, in memory and
// on disk. Skipped while minimized/maximized, whose rect isn't a size the
// user chose to come back to.
static void RememberNoteSize(HWND note, ProjectListHudState* state) {
    RECT r;
    if (!state || IsIconic(note) || IsZoomed(note) || !GetWindowRect(note, &r)) return;
    state->noteWidth = (int)(r.right - r.left);
    state->noteHeight = (int)(r.bottom - r.top);
    SaveNotePopoverSize(state->noteWidth, state->noteHeight);
}

// Text box filling the popover, Close button in the bottom-right corner.
static void LayoutNoteWindow(HWND note, ProjectListHudState* state) {
    RECT rc;
    GetClientRect(note, &rc);
    int buttonTop = (int)rc.bottom - kNotePad - kNoteButtonHeight;
    if (state->noteEdit) {
        MoveWindow(state->noteEdit, kNotePad, kNotePad, std::max(0, (int)rc.right - 2 * kNotePad),
                   std::max(0, buttonTop - 2 * kNotePad), TRUE);
    }
    HWND close = GetDlgItem(note, kNoteCloseButtonId);
    if (close) {
        MoveWindow(close, (int)rc.right - kNotePad - kNoteButtonWidth, buttonTop, kNoteButtonWidth, kNoteButtonHeight,
                   TRUE);
    }
    // Opposite end from Close: it fills the note rather than dismissing it,
    // and sitting next to Close is how it would get clicked by accident.
    HWND templateButton = GetDlgItem(note, kNoteTemplateButtonId);
    if (templateButton) {
        MoveWindow(templateButton, kNotePad, buttonTop, kNoteButtonWidth, kNoteButtonHeight, TRUE);
    }
    HWND undo = GetDlgItem(note, kNoteUndoButtonId);
    if (undo) {
        MoveWindow(undo, kNotePad + kNoteButtonWidth + kNoteGap, buttonTop, kNoteButtonWidth, kNoteButtonHeight,
                   TRUE);
    }
}

// Replaces the note's whole text with `body`, through the control, so the
// usual EN_CHANGE -> autosave path records it like anything else typed --
// and then saves at once rather than waiting out the idle delay, since a
// template is a deliberate action worth having on disk immediately.
// Rich Edit resets a paragraph's tab stops when the text is replaced in
// code, so the note's own (narrower) stops go back on after every wholesale
// replacement -- see ApplyNoteTabStops.
static void ReapplyNoteTabStops(ProjectListHudState* state) {
    if (!state || !state->noteEdit) return;
    NoteEditBox box = {state->noteEdit, state->noteRich, state->noteFont};
    ApplyNoteTabStops(box);
}

// Puts `text` into the box in place of whatever is there, recording what it
// replaced so Undo can bring it back, and saves at once rather than waiting
// out the idle delay -- a replacement is one deliberate act, not typing.
// noteSuppressChange keeps the EN_CHANGE this causes from being recorded a
// second time as an edit of the user's own.
static void ReplaceNoteText(ProjectListHudState* state, const std::wstring& text) {
    if (!state || !state->noteEdit) return;
    RecordNoteRevision(state, state->noteText, true);
    state->noteSuppressChange = true;
    SetWindowTextW(state->noteEdit, LfToCrLf(text).c_str());
    state->noteSuppressChange = false;
    ReapplyNoteTabStops(state);
    std::wstring now;
    if (NoteTextOf(state->noteEdit, state->noteRich, now)) {
        state->noteText = now;
        SendMessageW(state->noteEdit, EM_SETSEL, (WPARAM)now.size(), (LPARAM)now.size());
        SendMessageW(state->noteEdit, EM_SCROLLCARET, 0, 0);
    }
    SaveNoteNow(state);
    SetFocus(state->noteEdit);
}

// The "Undo" button: back to the newest version in the history, which is
// then dropped, so pressing it repeatedly walks back through the session's
// edits to the note as it was when the popover opened. Deliberately not
// wired to the text box's own undo (Ctrl+Z still does that): this steps
// through whole versions, including the one a template replaced, which the
// control's own undo does not cover once the text has been set in code.
static void UndoNote(ProjectListHudState* state) {
    if (!state || state->noteHistory.empty()) return;
    std::wstring previous = state->noteHistory.back();
    state->noteHistory.pop_back();
    // Record nothing for the undo itself -- its own revision would just be
    // the state being undone, and Undo would then never get any further back.
    state->noteSuppressChange = true;
    SetWindowTextW(state->noteEdit, LfToCrLf(previous).c_str());
    state->noteSuppressChange = false;
    ReapplyNoteTabStops(state);
    std::wstring now;
    if (NoteTextOf(state->noteEdit, state->noteRich, now)) {
        state->noteText = now;
        SendMessageW(state->noteEdit, EM_SETSEL, (WPARAM)now.size(), (LPARAM)now.size());
        SendMessageW(state->noteEdit, EM_SCROLLCARET, 0, 0);
    }
    SaveNoteNow(state);
    SyncNoteUndoButton(state);
    SetFocus(state->noteEdit);
    Log(L"hud note: undo for [%ls], %zu earlier version(s) left", state->noteKey.c_str(), state->noteHistory.size());
}

static void FillNoteFromTemplate(ProjectListHudState* state, const std::wstring& name, const std::wstring& body) {
    if (!state || !state->noteEdit) return;
    ReplaceNoteText(state, body);
    Log(L"hud note: filled [%ls] from template [%ls]", state->noteKey.c_str(), name.c_str());
}

// The "Template" button: lists the stored templates (see note_template.h)
// and puts the chosen one into the note. A template replaces the note
// wholesale rather than being inserted at the caret -- that is what "fill
// the template to the note" asks for -- so a note that already has something
// in it asks first, naming what would be lost. An empty note takes the
// template straight away, since there is nothing to lose.
//
// The list always comes up as a menu, even for a single template, so what is
// about to be dropped in is named before it happens rather than after.
static void ShowNoteTemplateMenu(HWND note, ProjectListHudState* state) {
    if (!state || !state->noteEdit) return;
    std::vector<NoteTemplate> templates = LoadNoteTemplates();
    if (templates.empty()) {
        MessageBoxW(note,
                    L"No note templates are saved yet.\r\n\r\nAdd one from the tray icon's menu: "
                    L"\"Note Templates...\".",
                    L"Note Templates", MB_OK | MB_ICONINFORMATION);
        return;
    }

    HMENU menu = CreatePopupMenu();
    for (size_t i = 0; i < templates.size(); i++) {
        AppendMenuW(menu, MF_STRING, i + 1, templates[i].name.c_str());
    }
    RECT button;
    GetWindowRect(GetDlgItem(note, kNoteTemplateButtonId), &button);
    // The popover is already foreground here (its button was just clicked),
    // but a menu whose owner isn't will not dismiss on an outside click --
    // same reason the hub's own menus do this.
    RequestForeground(note, FocusTargetKind::OwnUi, L"note-template-menu");
    // Opens upward from the button's top edge (TPM_BOTTOMALIGN), not down
    // from its top-left corner: anchored at the corner, a menu of one short
    // template lands exactly on top of the button and reads as the button
    // having relabelled itself rather than as a menu. Upward also suits
    // where this button is -- the bottom of a popover that itself sits just
    // above the taskbar, so there's no room below it.
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN, button.left, button.top - 2, 0,
                             note, nullptr);
    DestroyMenu(menu);
    if (cmd <= 0 || (size_t)cmd > templates.size()) return;
    const NoteTemplate& picked = templates[cmd - 1];

    std::wstring current;
    bool read = NoteTextOf(state->noteEdit, state->noteRich, current);
    if (!read) {
        // The box couldn't be read, so there is no telling what would be
        // overwritten -- see NoteTextOf.
        LogWarn(L"hud note: couldn't read the note box, not filling it from template [%ls]", picked.name.c_str());
        return;
    }
    if (!TrimWhitespace(current).empty()) {
        std::wstring prompt = L"Replace this note with the template \"" + picked.name +
                              L"\"?\r\n\r\nThe note's current text is overwritten and not kept anywhere.";
        if (MessageBoxW(note, prompt.c_str(), L"Replace note with template",
                        MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
            Log(L"hud note: template [%ls] declined, note left as it was", picked.name.c_str());
            return;
        }
    }
    FillNoteFromTemplate(state, picked.name, picked.body);
}

// Same WNDPROC swap as AliasEditSubclassProc, for the note's text box: the
// only key it needs to intercept is Escape (the EDIT would otherwise just
// swallow it), which closes the popover like the Close button. Enter is left
// alone -- ES_WANTRETURN means it inserts a newline, which is the whole
// point of a multiline note.
static LRESULT CALLBACK NoteEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC origProc = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
        PostMessageW(GetParent(hwnd), WM_CLOSE, 0, 0);
        return 0;
    }
    // The note's own editing behaviour -- checklist markers, Enter, Ctrl+L,
    // Tab -- gets first refusal (see note_editing.h); everything it doesn't
    // take is ordinary text editing. GWLP_USERDATA on the popover is the HUD
    // state, and only for the box it created -- a message arriving while the
    // popover is being torn down finds nothing and goes straight to the
    // control.
    ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(GetParent(hwnd), GWLP_USERDATA);
    if (state && state->noteEdit == hwnd) {
        NoteEditBox box = {hwnd, state->noteRich, state->noteFont};
        NoteEditHandled note = HandleNoteEditMessage(box, msg, wParam, lParam);
        // The edit went in through the control, so EN_CHANGE has already
        // recorded the step for Undo; this only skips the idle delay.
        if (note.saveNow) SaveNoteNow(state);
        if (note.handled) return note.result;
    }
    return CallWindowProcW(origProc, hwnd, msg, wParam, lParam);
}

// The note popover: GWLP_USERDATA is the HUD's state, whose note* fields it
// owns for as long as it exists.
static LRESULT CALLBACK ProjectNoteWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_COMMAND:
            if (!state) break;
            if (HIWORD(wParam) == EN_CHANGE && (HWND)lParam == state->noteEdit) {
                if (state->noteSuppressChange) return 0; // the text was replaced in code, not typed
                std::wstring now;
                if (NoteTextOf(state->noteEdit, state->noteRich, now) && now != state->noteText) {
                    RecordNoteRevision(state, state->noteText, false);
                    state->noteText = now;
                }
                // Restarted on every keystroke, so the write lands once
                // typing has paused rather than once per character.
                SetTimer(hwnd, kNoteSaveTimerId, kNoteSaveDelayMs, nullptr);
                return 0;
            }
            if (LOWORD(wParam) == kNoteCloseButtonId) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            if (LOWORD(wParam) == kNoteTemplateButtonId) {
                ShowNoteTemplateMenu(hwnd, state);
                return 0;
            }
            if (LOWORD(wParam) == kNoteUndoButtonId) {
                UndoNote(state);
                return 0;
            }
            break;
        case WM_NOTIFY: {
            // Ctrl+left-click on a detected URL opens it in the browser.
            // Rich Edit would follow a plain click too, but Ctrl+click is
            // what this is asked to do (and what an editor does), so a bare
            // click is left to place the caret as anywhere else in the text.
            // Every other EN_LINK message (WM_SETCURSOR above all, which is
            // what puts the hand cursor over a link) falls through to the
            // default handling.
            if (!state || !state->noteRich) break;
            NMHDR* hdr = (NMHDR*)lParam;
            if (!hdr || hdr->code != EN_LINK || hdr->hwndFrom != state->noteEdit) break;
            ENLINK* link = (ENLINK*)lParam;
            if (link->msg != WM_LBUTTONDOWN || (GetKeyState(VK_CONTROL) & 0x8000) == 0) break;
            OpenNoteLink(LinkTextInRange(state->noteEdit, link->chrg));
            return 1; // handled: don't also start a selection drag from the click
        }
        case WM_TIMER:
            if (wParam == kNoteSaveTimerId) {
                SaveNoteNow(state);
                return 0;
            }
            break;
        case WM_SIZE:
            if (state) LayoutNoteWindow(hwnd, state);
            return 0;
        case WM_EXITSIZEMOVE:
            // Persisted as soon as the drag ends rather than only on close,
            // so a size the user just chose isn't lost if the app never gets
            // a clean shutdown.
            if (state) RememberNoteSize(hwnd, state);
            return 0;
        case WM_GETMINMAXINFO: {
            // The text box and Close button need a floor to lay out in.
            MINMAXINFO* mmi = (MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.x = kNoteMinWidth;
            mmi->ptMinTrackSize.y = kNoteMinHeight;
            return 0;
        }
        case WM_ACTIVATE:
            // Switching away is the other moment the text has to be safe,
            // not just the idle timer: the user may click straight into
            // another app and never come back to this window.
            if (LOWORD(wParam) == WA_INACTIVE) SaveNoteNow(state);
            else if (state && state->noteEdit) SetFocus(state->noteEdit);
            return 0;
        case WM_CLOSE: {
            SaveNoteNow(state);
            // Still unsaved means the write failed, or the box couldn't be
            // read to write from (see SaveNoteNow). Either way the text would
            // go with the window, so ask instead of discarding it quietly --
            // and ask rather than simply refusing, so a popover that can't be
            // saved for any reason still can't trap the user in it. Keeping
            // it open is the default button.
            std::wstring text;
            bool unsaved = state && state->noteEdit &&
                           (!NoteTextOf(state->noteEdit, state->noteRich, text) || text != state->noteSavedText);
            if (unsaved) {
                int answer = MessageBoxW(hwnd,
                                         L"This note couldn't be saved to notes.ini.\r\n\r\n"
                                         L"Cancel keeps the popover open so you can copy the text out. "
                                         L"OK closes it and discards what isn't saved.",
                                         L"Note not saved", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
                if (answer != IDOK) return 0;
                LogWarn(L"hud note: closed [%ls] with unsaved text, at the user's choice", state->noteKey.c_str());
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY:
            if (state) {
                SaveNoteNow(state); // reached without WM_CLOSE when the HUD itself goes away
                KillTimer(hwnd, kNoteSaveTimerId);
                RememberNoteSize(hwnd, state);
                state->noteWindow = nullptr;
                state->noteEdit = nullptr;
                state->noteRich = false;
                state->noteHistory.clear();
                state->noteText.clear();
                state->noteKey.clear();
                state->noteSavedText.clear();
                if (state->noteFont) {
                    DeleteObject(state->noteFont);
                    state->noteFont = nullptr;
                }
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void RegisterProjectNoteClass(HINSTANCE hInstance) {
    static bool registered = false;
    if (registered) return;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = ProjectNoteWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kProjectNoteClassName;
    RegisterClassW(&wc);
    registered = true;
}

// Opens the note popover for `entry`: one large text box for whatever
// the user wants to keep against this project, and a Close button. There is
// no Save button and nothing to press -- the text is written by itself
// kNoteSaveDelayMs after the last keystroke, again whenever the popover is
// deactivated, and again when it closes, and a write that fails blocks the
// close instead of losing the text (see SaveNoteNow and WM_CLOSE).
//
// The note is stored against the item's alias key (see project_note.h), the
// same key as its alias and its drag-order slot, so it follows the
// folder/repo across window and app restarts. Only one popover exists at a
// time: opening it for another item saves and closes the previous one first.
//
// An owned top-level window, like the alias edit box, rather than anything
// the HUD draws itself -- the HUD paints via UpdateLayeredWindow, which
// child controls don't reliably composite over (see BeginAliasEditBox).
//
// `anchor` (screen coords) is what the popover opens above: the hub item
// the menu was opened from, or the window's own border label chip when it
// came from there (see ShowProjectItemMenuForWindow).
static void ShowNoteEditor(HWND hud, ProjectListHudState* state, const ProjectListHudEntry& entry,
                           const RECT& anchor) {
    if (!state) return;
    if (entry.aliasKey.empty()) return;

    if (state->noteWindow) {
        if (state->noteKey == entry.aliasKey) { // already open for this project -- just raise it
            RequestForeground(state->noteWindow, FocusTargetKind::OwnUi, L"hud-note");
            return;
        }
        DestroyWindow(state->noteWindow); // WM_DESTROY saves it and clears the note* fields
    }

    // Size, in order of preference: where the user left it this run, the
    // size saved from an earlier run, then the default.
    int width = kNoteDefaultWidth, height = kNoteDefaultHeight;
    if (state->noteWidth > 0 && state->noteHeight > 0) {
        width = state->noteWidth;
        height = state->noteHeight;
    } else {
        NotePopoverSize saved = LoadNotePopoverSize();
        if (saved.found) {
            width = saved.width;
            height = saved.height;
        }
    }

    // Centred over whatever it was opened from and sitting just above it,
    // clamped into that monitor's work area so it can't open off-screen or
    // under the taskbar.
    int x = (int)((anchor.left + anchor.right) / 2) - width / 2;
    int y = (int)anchor.top - height - kProjectListGap;
    MONITORINFO mi = {sizeof(mi)};
    HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        // A size saved on a bigger monitor mustn't open off the edge of this one.
        width = ClampInt(width, kNoteMinWidth, std::max(kNoteMinWidth, (int)(mi.rcWork.right - mi.rcWork.left)));
        height = ClampInt(height, kNoteMinHeight, std::max(kNoteMinHeight, (int)(mi.rcWork.bottom - mi.rcWork.top)));
        x = (int)((anchor.left + anchor.right) / 2) - width / 2;
        y = (int)anchor.top - height - kProjectListGap;
        x = ClampInt(x, (int)mi.rcWork.left, std::max((int)mi.rcWork.left, (int)mi.rcWork.right - width));
        y = ClampInt(y, (int)mi.rcWork.top, std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - height));
    }

    HINSTANCE hInstance = (HINSTANCE)GetWindowLongPtrW(hud, GWLP_HINSTANCE);
    RegisterProjectNoteClass(hInstance);
    std::wstring title = L"Note: " + entry.label;
    HWND note = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kProjectNoteClassName, title.c_str(),
                                WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN, x, y, width,
                                height, hud, nullptr, hInstance, nullptr);
    if (!note) {
        LogWarn(L"hud note: couldn't create the note popover, lastError=%lu", GetLastError());
        return;
    }
    SetWindowLongPtrW(note, GWLP_USERDATA, (LONG_PTR)state);

    // A Rich Edit, so URLs in the note are detected, drawn as links and
    // clickable (see EM_AUTOURLDETECT below and the EN_LINK handler); a plain
    // EDIT can't style part of its text at all. If Msftedit.dll isn't there,
    // fall back to a plain EDIT: notes still work, just without links.
    std::wstring existing = LoadProjectNote(entry.aliasKey);
    std::wstring initial = LfToCrLf(existing);
    const DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE |
                            ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL;
    bool rich = EnsureRichEditLoaded();
    HWND edit = nullptr;
    if (rich) {
        edit = CreateWindowExW(0, MSFTEDIT_CLASS, nullptr, editStyle, 0, 0, 0, 0, note, nullptr, hInstance, nullptr);
        if (!edit) {
            LogWarn(L"hud note: Rich Edit box wouldn't be created, lastError=%lu -- falling back to a plain box",
                    GetLastError());
            rich = false;
        }
    }
    if (!edit) {
        edit = CreateWindowExW(0, L"EDIT", initial.c_str(), editStyle, 0, 0, 0, 0, note, nullptr, hInstance, nullptr);
    }
    if (!edit) {
        LogWarn(L"hud note: couldn't create the note text box, lastError=%lu", GetLastError());
        DestroyWindow(note);
        return;
    }
    HWND button = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0,
                                  0, note, (HMENU)(UINT_PTR)kNoteCloseButtonId, hInstance, nullptr);
    HWND templateButton =
        CreateWindowExW(0, L"BUTTON", L"Template", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                        note, (HMENU)(UINT_PTR)kNoteTemplateButtonId, hInstance, nullptr);
    HWND undoButton = CreateWindowExW(0, L"BUTTON", L"Undo",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON, 0, 0, 0, 0,
                                      note, (HMENU)(UINT_PTR)kNoteUndoButtonId, hInstance, nullptr);

    state->noteWindow = note;
    state->noteEdit = edit;
    state->noteRich = rich;
    state->noteKey = entry.aliasKey;
    state->noteSavedText = existing;
    state->noteText = existing;
    state->noteHistory.clear(); // history is per-open: what Undo offers is this session's own edits
    state->noteRevisionTick = 0;
    state->noteSuppressChange = false;
    state->noteFont = CreateHudFont(std::max(14, state->fontSize + 1), FW_NORMAL);
    SendMessageW(edit, WM_SETFONT, (WPARAM)state->noteFont, TRUE);
    if (button) SendMessageW(button, WM_SETFONT, (WPARAM)state->noteFont, TRUE);
    if (templateButton) SendMessageW(templateButton, WM_SETFONT, (WPARAM)state->noteFont, TRUE);
    if (undoButton) SendMessageW(undoButton, WM_SETFONT, (WPARAM)state->noteFont, TRUE);
    if (rich) {
        // Order matters: raise the length cap and turn detection on before
        // the text goes in, so a long note isn't clipped and its URLs are
        // already marked up when it first appears. The event mask comes last
        // -- a Rich Edit sends EN_CHANGE only when ENM_CHANGE asks for it
        // (unlike a plain EDIT), which the autosave timer depends on, and
        // setting it after the initial text keeps that text from counting as
        // an edit.
        SendMessageW(edit, EM_EXLIMITTEXT, 0, (LPARAM)kNoteTextLimit);
        // Plain TRUE rather than AURL_ENABLEURL: that name is only declared
        // at _RICHEDIT_VER 0x0800, and its value is the same 1 that has
        // always meant "detect URLs" -- no reason to pull in the Windows 8
        // declarations for a constant this already is.
        SendMessageW(edit, EM_AUTOURLDETECT, TRUE, 0);
        SetWindowTextW(edit, initial.c_str());
        SendMessageW(edit, EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_LINK);
    } else {
        SendMessageW(edit, EM_SETLIMITTEXT, 0, 0); // 0 means no limit for a multiline EDIT
    }
    // Half-width tab stops, for both control types -- the default jump is
    // most of a narrow popover for one level of nesting.
    NoteEditBox tabBox = {edit, rich, state->noteFont};
    ApplyNoteTabStops(tabBox);
    SendMessageW(edit, EM_SETSEL, (WPARAM)initial.size(), (LPARAM)initial.size()); // caret at the end
    SendMessageW(edit, EM_SCROLLCARET, 0, 0);

    WNDPROC origProc = (WNDPROC)SetWindowLongPtrW(edit, GWLP_WNDPROC, (LONG_PTR)NoteEditSubclassProc);
    SetWindowLongPtrW(edit, GWLP_USERDATA, (LONG_PTR)origProc);

    LayoutNoteWindow(note, state);
    ShowWindow(note, SW_SHOW);
    RequestForeground(note, FocusTargetKind::OwnUi, L"hud-note");
    SetFocus(edit);
    Log(L"hud note: opened for [%ls], %zu existing chars, links %ls", entry.label.c_str(), existing.size(),
        rich ? L"on" : L"off (plain box)");
}

// Opens the per-project menu for `entry` at `screenPt`. Everything it
// offers comes from `entry` itself rather than from the hub's own copy, so
// the same menu serves a right-click on a hub item and one on that window's
// border label chip (see ShowProjectItemMenuForWindow) -- `index` is the
// entry's hub item, or -1 when it has none, and only decides whether the
// hub's displayed text can be updated on the spot. `anchor` (screen coords)
// is what the alias box and the note popover position themselves against:
// the hub item, or the label chip.
//
// `entry` is taken by value deliberately: TrackPopupMenu below runs a modal
// loop that keeps pumping this app's timers, so a sync behind the menu can
// rebuild state->entries while it's up -- a reference into that vector
// wouldn't survive until the command is acted on.
static void ShowItemContextMenu(HWND hud, ProjectListHudState* state, int index, ProjectListHudEntry entry,
                                POINT screenPt, const RECT& anchor) {
    // Groups top to bottom: note, restart/reopen, AI CLI, directory, window, alias, favourites, close. No path means VS
    // Code hasn't recorded this window's folder in its own workspaceStorage
    // (e.g. a multi-root workspace) -- nothing to copy/open in Explorer or
    // for a favourite to reopen later, so the directory and favourites
    // groups are left off entirely rather than shown disabled, leaving just
    // the alias group. Once a folder IS already a favourite, the favourites
    // item toggles to "Remove from Favourites" instead -- same removal is
    // also still offered from the "+" button's own menu (see
    // ShowNewWindowButtonMenu), for a favourite that isn't currently
    // open as a hub item.
    // While loading (see ProjectListHudEntry::loading), this window's
    // path/alias may not be known yet, or may still change -- an alias set
    // now would key it to a rawLabel that's about to be replaced, silently
    // orphaning it once VS Code's title/worktree mapping settles. Rather
    // than a menu whose shape/enabled-state shifts as that data trickles
    // in, show every possible item, all disabled, so it's unambiguous:
    // nothing here is usable yet.
    // "Restart" closes this window and opens its folder again as the same
    // assistant profile; "Reopen As" does the same as another one (any
    // configured profile but the window's own) -- see vscode_cli.h's
    // CloseAndReopenVSCodeWindows. Left off with no path, or, for Reopen
    // As, when there's no other profile. A terminal item has "Open in New
    // Window As" in its place, which opens its folder in VS Code without
    // touching the terminal.
    if (!state) return;
    bool loading = entry.loading;
    bool hasPath = !loading && !entry.path.empty();
    bool alreadyFav = hasPath && EntryIsFavourite(entry);
    bool hasAlias = !loading && entry.label != entry.rawLabel;

    HMENU menu = CreatePopupMenu();
    UINT itemFlags = MF_STRING | (loading ? MF_GRAYED : 0);
    // Free-text note kept against this project (see ShowNoteEditor), first
    // in the menu: it's the one item here that's reached often and for its
    // own sake, rather than to do something to the window. Disabled while
    // loading for the same reason as the alias items -- it's keyed by
    // rawLabel, which may still change.
    // Temporarily hidden: the note feature is parked, so the item isn't
    // offered. The id 9 handler stays in place.
    // AppendMenuW(menu, itemFlags, 9, L"Note");
    // AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    // Reopen As ids: kReopenAsBase + the configured profile's index.
    // Open in CLI ids: kOpenCliBase + the CLI-capable profile's index.
    // Open in VS Code As ids (a terminal item only): kOpenAsBase + the
    // configured profile's index. Decoded back on return below, highest
    // base first.
    const UINT kReopenAsBase = 0x100, kOpenCliBase = 0x200, kOpenAsBase = 0x300;
    const std::vector<std::wstring> profiles = ConfiguredProfileIds();
    const std::vector<std::wstring> cliProfiles = AiCliProfileIds();
    if (loading && !entry.aiTerminal) {
        AppendMenuW(menu, itemFlags, 10, L"Restart");
        if (!profiles.empty()) AppendMenuW(menu, itemFlags, 0, L"Reopen As");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    } else if ((hasPath || entry.emptyWindow) && !entry.aiTerminal) {
        // "Reopen As" closes the window and opens its folder again as
        // another account -- there is no equivalent for a terminal: a CLI
        // session is started, not reopened, and "Open in CLI" below
        // already starts one as any account without disturbing this one.
        // "Restart" is the same close-and-open-again, but as the account
        // the window already runs -- the per-window form of the tray's
        // Restart All Windows. Only offered when that account is known:
        // without it the window would come back as None, which is not a
        // restart.
        bool restartShown = entry.profileKnown;
        if (restartShown) AppendMenuW(menu, MF_STRING, 10, L"Restart");
        HMENU reopenMenu = CreatePopupMenu();
        for (size_t slot = 0; slot < profiles.size(); slot++) {
            const std::wstring& profile = profiles[slot];
            if (entry.profileKnown && SameProfile(profile, entry.profile)) continue;
            AppendProfileMenuItem(reopenMenu, kReopenAsBase + (UINT)slot, profile);
        }
        bool reopenShown = GetMenuItemCount(reopenMenu) > 0;
        if (reopenShown) {
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)reopenMenu, L"Reopen As");
        } else {
            DestroyMenu(reopenMenu);
        }
        if (restartShown || reopenShown) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    } else if (hasPath && entry.aiTerminal) {
        // A terminal has no window to reopen as another account, but its
        // folder can still be opened in VS Code -- and without this item it
        // could not be, from here: the rest of this menu only ever starts
        // another CLI session, so a project the hub opened a CLI session in
        // could be reopened as a CLI session only. This takes the place
        // "Reopen As" has on a window item, but behaves like "Open in AI
        // CLI" below: a launch beside the terminal, which is left running,
        // so every account is listed -- this one's included.
        if (profiles.empty()) {
            AppendMenuW(menu, MF_STRING, kOpenAsBase, L"Open in VS Code");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        } else {
            HMENU openAsMenu = CreatePopupMenu();
            for (size_t slot = 0; slot < profiles.size(); slot++) {
                AppendProfileMenuItem(openAsMenu, kOpenAsBase + (UINT)slot, profiles[slot]);
            }
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)openAsMenu, L"Open in VS Code As");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
    }
    // "Open in CLI" starts a terminal CLI session for this item's folder
    // (see ai_cli.h) -- a launch alongside the window, not a replacement for
    // it, so unlike "Reopen As" it doesn't touch the window and the item's
    // own account is listed too. Left off with no path: a CLI session with
    // nowhere to run is just a shell in the user's home folder, which the
    // "+" button's "Start CLI" already offers.
    if (hasPath || loading) {
        AppendCliMenu(menu, kOpenCliBase, cliProfiles, L"Open in CLI", loading, true);
        AppendMenuW(menu, itemFlags, 5, L"Copy Directory Path");
        AppendMenuW(menu, itemFlags, 6, L"Open Directory in File Explorer");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    // Enabled while loading, like Close Window: it needs only the window.
    AppendMenuW(menu, MF_STRING, 8, L"Fit to Screen");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, itemFlags, 1, L"Set Alias...");
    if (hasAlias || loading) AppendMenuW(menu, itemFlags, 2, L"Clear Alias");
    if (hasPath || loading) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, itemFlags, alreadyFav ? 4 : 3, alreadyFav ? L"Remove from Favourites" : L"Add to Favourites");
    }
    // Always last, in its own group. Stays enabled while loading: closing
    // doesn't depend on the path/alias that's still settling, and a window
    // stuck loading is exactly one you might want gone.
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 7, L"Close Window");

    RequestForeground(hud, FocusTargetKind::OwnUi,
                      L"item-context-menu"); // required so the menu dismisses correctly on an outside click
    // Deliberately no TPM_RIGHTBUTTON: that flag restricts item *selection*
    // to the right mouse button, but the universal convention (and the only
    // thing a user would naturally try) is right-click to open, then
    // left-click to pick an item -- TPM_RIGHTBUTTON would silently eat that.
    state->contextMenuOpen = true; // see UpdateProjectListHud's guard
    SyncItemTooltip(hud, state);   // the menu covers the item; its tooltip shouldn't sit over the menu
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, hud, nullptr);
    state->contextMenuOpen = false;
    DestroyMenu(menu); // recursively destroys the Reopen As, Open in CLI and Open in VS Code As submenus too
    if (cmd >= (int)kOpenAsBase) {
        size_t slot = (size_t)(cmd - (int)kOpenAsBase);
        if (!profiles.empty() && slot >= profiles.size()) return;
        const std::wstring profile = profiles.empty() ? std::wstring() : profiles[slot];
        Log(L"hud item menu: [%ls] -> Open in VS Code As [%ls]", entry.label.c_str(),
            ProfileName(profile).c_str());
        OpenNewVSCodeWindow(AnyTrackedWindow(state), entry.path, L"hud-item-open-in-new-window", profile);
        return;
    }
    if (cmd >= (int)kOpenCliBase) {
        size_t slot = (size_t)(cmd - (int)kOpenCliBase);
        if (!cliProfiles.empty() && slot >= cliProfiles.size()) return;
        std::wstring profile = cliProfiles.empty() ? std::wstring() : cliProfiles[slot];
        Log(L"hud item menu: [%ls] -> Open in CLI as [%ls]", entry.label.c_str(), ProfileName(profile).c_str());
        OpenAiCliSession(entry.path, L"hud-item-open-in-ai-cli", profile);
        return;
    }
    if (cmd >= (int)kReopenAsBase) {
        size_t slot = (size_t)(cmd - (int)kReopenAsBase);
        if (slot >= profiles.size()) return;
        const std::wstring& profile = profiles[slot];
        Log(L"hud item menu: [%ls] -> Reopen As [%ls]", entry.label.c_str(), ProfileName(profile).c_str());
        ReopenWindow w;
        w.target = entry.target;
        w.folder = entry.path;
        w.profile = profile;
        w.label = entry.label;
        CloseAndReopenVSCodeWindows({w}, false, L"hud-item-reopen-as");
        return;
    }
    if (cmd > 0) {
        static const wchar_t* const kActions[] = {L"", L"Set Alias", L"Clear Alias", L"Add to Favourites",
                                                  L"Remove from Favourites", L"Copy Directory Path",
                                                  L"Open Directory in File Explorer", L"Close Window",
                                                  L"Fit to Screen", L"Note", L"Restart"};
        Log(L"hud item menu: [%ls] -> %ls", entry.label.c_str(),
            cmd < (int)(sizeof(kActions) / sizeof(kActions[0])) ? kActions[cmd] : L"?");
    }
    if (cmd == 1) BeginAliasEdit(hud, state, index, entry, anchor);
    else if (cmd == 2) ClearAlias(hud, state, index, entry);
    else if (cmd == 3) {
        AddFavourite(entry.label, entry.path, entry.aliasKey);
    } else if (cmd == 4) {
        RemoveFavourite(entry.path);
    } else if (cmd == 5) {
        CopyPathToClipboard(hud, entry.path);
    } else if (cmd == 6) {
        OpenPathInExplorer(entry.path);
    } else if (cmd == 7) {
        // Same request as the window's own X button -- VS Code still gets
        // to prompt about unsaved changes (see CloseVSCodeWindow). The
        // window may have gone while the menu was up.
        if (IsWindow(entry.target)) {
            CloseVSCodeWindow(entry.target);
            Log(L"hud item close: sent WM_CLOSE to [%ls]", entry.label.c_str());
        }
    } else if (cmd == 8) {
        if (IsWindow(entry.target)) {
            FitVSCodeWindowToScreen(entry.target);
            RequestForeground(entry.target, FocusTargetKind::ExternalWindow, L"hud-item-fit-to-screen");
        }
    } else if (cmd == 9) {
        ShowNoteEditor(hud, state, entry, anchor);
    } else if (cmd == 10) {
        ReopenWindow w;
        w.target = entry.target;
        w.folder = entry.path;
        w.profile = entry.profile;
        w.label = entry.label;
        CloseAndReopenVSCodeWindows({w}, false, L"hud-item-restart");
    }
}

// The same menu, for a right-click on a VS Code window's own border label
// chip (see overlay.h) rather than on a hub item: `entry` is built by the
// caller from what it tracks about that window, so this works whether or
// not the hub is on, and `labelRect` (screen coords) is the chip itself, so
// the alias box opens over the label and the note popover above it. The
// menu is still owned by the hub window -- it's this app's only ordinary
// top-level window, and a popup menu needs an owner that can take the
// foreground (the overlay is WS_EX_NOACTIVATE and click-through).
void ShowProjectItemMenuForWindow(HWND hud, const ProjectListHudEntry& entry, POINT screenPt,
                                  const RECT& labelRect) {
    ProjectListHudState* state = hud ? (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA) : nullptr;
    if (!state || !entry.target) return;
    int index = -1;
    for (size_t i = 0; i < state->entries.size(); i++) {
        if (state->entries[i].target == entry.target) {
            index = (int)i;
            break;
        }
    }
    // The chip is only as wide as its own text, which can leave too little
    // room to type an alias into. Widen what the alias box and the note
    // popover anchor to -- rightwards, since the chip sits at the window's
    // top-left corner -- to the same minimum a favourite's alias box uses.
    RECT anchor = labelRect;
    anchor.right = std::max(anchor.right, anchor.left + state->fontSize * 16);
    Log(L"label menu: opened for [%ls]%ls", entry.label.c_str(), index < 0 ? L" (no hub item)" : L"");
    ShowItemContextMenu(hud, state, index, entry, screenPt, anchor);
}

// What the "as Last" item does for `folder`: which account it opens as --
// also whose icon the item carries -- and whether it opens a VS Code window
// or an AI CLI session, the two ways the hub can open a project.
struct LastOpen {
    std::wstring profile; // empty: the folder names no account to reopen as, so there is no item
    bool aiCli = false;   // open it the way ai_cli.h does rather than vscode_cli.h
};

// Where that comes from: this app's own record of what it last did with the
// folder (see recents.h) decides a CLI session, since VS Code knows nothing
// about one and would otherwise turn every reopen into a window. For a
// window it is VS Code's association that answers, because that is the
// account a window will actually open with whoever launched it, with the
// app's record as the fallback for a folder VS Code has never opened at all
// -- every folder that has only ever had a CLI session in it, which used to
// have no item. Empty when neither knows, or when the account either names
// is no longer configured or is switched off; a CLI session on an account
// whose provider has no CLI any more falls back to a window.
static LastOpen LastOpenForFolder(const std::wstring& folder) {
    RecentLaunch launch;
    const Profile* launched = LastLaunchForFolder(folder, launch) && ProfileEnabled(launch.profile)
                                  ? FindProfile(launch.profile)
                                  : nullptr;
    if (launched && launch.kind == LaunchKind::AiCliSession && AiCliSupported(launched->type)) {
        return {launch.profile, true};
    }
    std::wstring associated = LastProfileForFolder(folder);
    if (!associated.empty()) return {associated, false};
    if (launched) return {launch.profile, false};
    return {};
}

// Click on the fixed "+" new-window button. First "Start VS Code": with
// configured assistant accounts (see assistant_profile.h), a submenu lists
// their names and icons in slot order, with the first account bolded.
// Without any accounts, a plain item opens a window without an assistant.
// Then, after a separator, a "Recent" submenu
// holding the last `recent_folder_count` (10 by default) folders opened
// that still exist --
// the ones VS Code recorded and the ones this app launched, merged by
// recents.h's RecentProjectFolders -- most recent first, open or not,
// favourite or not -- and, after another separator, a "Favourites"
// submenu holding the saved favourite projects (see favourites.h) sorted by
// label. Each project is its own
// submenu -- hovering its name expands it to "Open in VS Code as Last"
// or "Open in CLI as Last", which reopens the project the way it was
// open last, on the account it was open as -- shown as the item's icon; see
// LastOpenForFolder, absent when the folder names none -- "Open in VS Code As" (a
// submenu of every profile it could open as -- see vscode_cli.h's
// OpenNewVSCodeWindow; on an open folder it just re-activates its window,
// whatever profile that runs), "Copy Directory Path" / "Open Directory in
// File Explorer" (as on a hub item), "Set Alias..." / "Clear Alias" (as on a hub
// item, but with the edit box above the "+" button, since the folder may not
// be open) and "Add to Favourites" / "Remove from Favourites". A plain
// Win32 popup menu item can't both carry its own click action and expand a
// submenu on hover, so nesting "open" one level down (rather than a bare
// top-level click) is what buys room for the other actions to live right
// next to it. This is the only way to open (or remove) a favourite that
// isn't currently open as a hub item -- ShowItemContextMenu's own "Remove
// from Favourites" only reaches a favourite while it's a live entry.
static void ShowNewWindowButtonMenu(HWND hud, ProjectListHudState* state, POINT screenPt) {
    const size_t recentFolderCount = (size_t)std::max(1, g_config.recentFolderCount);
    std::vector<FavouriteProject> favourites = LoadFavourites();
    const std::vector<std::wstring> profiles = ConfiguredProfileIds();
    const std::vector<std::wstring> cliProfiles = AiCliProfileIds();

    // Show each favourite by its live alias, so one set from here (or from
    // label_aliases.ini) shows without waiting for the folder to be opened.
    // A favourite with no recorded alias key (see FavouriteProject::aliasKey)
    // has its label taken as the alias of whichever key has it, else as the
    // raw label -- the only two things it can have been recorded as.
    for (FavouriteProject& f : favourites) {
        if (f.aliasKey.empty()) {
            std::wstring key = FindAliasKey(f.label);
            f.aliasKey = key.empty() ? f.label : key;
        }
        f.label = ResolveAlias(f.aliasKey, f.aliasKey);
    }

    std::stable_sort(favourites.begin(), favourites.end(),
                     [](const FavouriteProject& a, const FavouriteProject& b) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS, a.label.c_str(), -1,
                               b.label.c_str(), -1, nullptr, nullptr, 0) == CSTR_LESS_THAN;
    });

    // Favourites first, then recent folders: `projects` is what every
    // per-project command id below indexes. A recent folder's alias key is
    // its open hub item's, else its favourite's, else worked out from the
    // folder (FolderAliasKey), so an alias set on any of them is the same one.
    std::vector<FavouriteProject> projects = favourites;
    const size_t favouriteCount = projects.size();
    for (const std::wstring& path : RecentProjectFolders(recentFolderCount)) {
        std::wstring aliasKey;
        for (const ProjectListHudEntry& e : state->entries) {
            if (!e.loading && _wcsicmp(e.path.c_str(), path.c_str()) == 0) {
                aliasKey = e.aliasKey;
                break;
            }
        }
        for (size_t i = 0; aliasKey.empty() && i < favouriteCount; i++) {
            if (_wcsicmp(projects[i].path.c_str(), path.c_str()) == 0) aliasKey = projects[i].aliasKey;
        }
        if (aliasKey.empty()) aliasKey = FolderAliasKey(path);
        projects.push_back({ResolveAlias(aliasKey, aliasKey), path, aliasKey});
    }

    // Command ids: per project i, toggle favourite = 1 + i, set alias =
    // kSetAliasBase + i, clear alias = kClearAliasBase + i, copy path =
    // kCopyPathBase + i, open in Explorer = kExplorerBase + i, open as the
    // account the folder was last opened as = kOpenLastBase + i, open as profile
    // slot j = kOpenAsBase + i*kOpenAsStride + j, open in the AI CLI as
    // profile slot j = kOpenCliBase + i*kOpenAsStride + j; start as profile
    // slot j = kStartAsBase + j and start the AI CLI as profile slot j in
    // its user profile folder = kStartCliBase + j*kStartCliStride (one past
    // that for a folder picked instead -- see AppendStartCliMenu), both well
    // above any project's -- decoded back on return below, highest base
    // first. Profile slots index only the
    // configured accounts, and the AI CLI's only those of them whose
    // provider CLI is installed (see AiCliProfileIds), so a project's
    // kOpenAsBase slot j and its kOpenCliBase slot j need not be the same
    // account.
    const UINT kSetAliasBase = 0x400, kClearAliasBase = 0x800;
    const UINT kCopyPathBase = 0xC00, kExplorerBase = 0x1000, kOpenLastBase = 0x1400;
    const UINT kOpenAsBase = 0x2000, kOpenAsStride = 16; // ten configured accounts
    const UINT kOpenCliBase = 0x4000; // same stride as kOpenAsBase
    const UINT kStartAsBase = 0x8000, kStartCliBase = 0x9000, kStartCliStride = 2;
    HMENU menu = CreatePopupMenu();
    if (profiles.empty()) {
        AppendMenuW(menu, MF_STRING, kStartAsBase, L"Start VS Code");
    } else {
        HMENU startMenu = CreatePopupMenu();
        for (size_t slot = 0; slot < profiles.size(); slot++) {
            AppendProfileMenuItem(startMenu, kStartAsBase + (UINT)slot, profiles[slot]);
        }
        SetMenuDefaultItem(startMenu, kStartAsBase, FALSE);
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)startMenu, L"Start VS Code");
    }
    // Same group as "Start VS Code": both start a fresh session with no
    // project, one as a window and one as a terminal CLI. With no project
    // there's no folder to run it in either, so each account expands once
    // more to which working directory to use -- see AppendStartCliMenu.
    AppendStartCliMenu(menu, kStartCliBase, kStartCliStride, cliProfiles);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    auto appendProjects = [&](size_t first, size_t last, const wchar_t* title, const wchar_t* emptyText) {
        HMENU listMenu = CreatePopupMenu();
        if (first == last) AppendMenuW(listMenu, MF_STRING | MF_GRAYED, 0, emptyText);
        for (size_t i = first; i < last; i++) {
            const FavouriteProject& p = projects[i];
            HMENU sub = CreatePopupMenu();
            // "...as Last" first: reopening a project the way it was open
            // last is the common case, and it saves the hover into the
            // submenu below. Which account that is shows as the item's icon
            // rather than in its text, while the text itself says which of
            // the two ways it opens. Left out entirely when there is no such
            // account -- see LastOpenForFolder, which is also what knows
            // about a project VS Code has never opened.
            const LastOpen last = profiles.empty() ? LastOpen() : LastOpenForFolder(p.path);
            if (!last.profile.empty()) {
                AppendMenuW(sub, MF_STRING, kOpenLastBase + (UINT)i,
                            last.aiCli ? L"Open in CLI as Last" : L"Open in VS Code as Last");
                SetProfileMenuIcon(sub, last.profile);
            }
            if (profiles.empty()) {
                AppendMenuW(sub, MF_STRING, kOpenAsBase + (UINT)i * kOpenAsStride, L"Open in VS Code");
            } else {
                HMENU asMenu = CreatePopupMenu();
                for (size_t slot = 0; slot < profiles.size(); slot++) {
                    AppendProfileMenuItem(asMenu, kOpenAsBase + (UINT)i * kOpenAsStride + (UINT)slot, profiles[slot]);
                }
                AppendMenuW(sub, MF_POPUP, (UINT_PTR)asMenu, L"Open in VS Code As");
            }
            AppendCliMenu(sub, kOpenCliBase + (UINT)i * kOpenAsStride, cliProfiles, L"Open in CLI", false,
                          false);
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(sub, MF_STRING, kCopyPathBase + (UINT)i, L"Copy Directory Path");
            AppendMenuW(sub, MF_STRING, kExplorerBase + (UINT)i, L"Open Directory in File Explorer");
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(sub, MF_STRING, kSetAliasBase + (UINT)i, L"Set Alias...");
            if (p.label != p.aliasKey) AppendMenuW(sub, MF_STRING, kClearAliasBase + (UINT)i, L"Clear Alias");
            AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(sub, MF_STRING, (UINT)(1 + i),
                        IsFavourite(p.path) ? L"Remove from Favourites" : L"Add to Favourites");
            AppendMenuW(listMenu, MF_POPUP, (UINT_PTR)sub, p.label.c_str());
        }
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)listMenu, title);
    };
    appendProjects(favouriteCount, projects.size(), L"Recent", L"(No Recent Folders)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    appendProjects(0, favouriteCount, L"Favourites", L"(No Favourites)");

    RequestForeground(hud, FocusTargetKind::OwnUi, L"new-window-button-menu");
    state->contextMenuOpen = true; // see UpdateProjectListHud's guard
    SyncItemTooltip(hud, state);   // the menu covers the item; its tooltip shouldn't sit over the menu
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD, screenPt.x, screenPt.y, 0, hud, nullptr);
    state->contextMenuOpen = false;
    DestroyMenu(menu); // recursively destroys the Start VS Code, Start CLI, Favourites, Recent, per-project,
                       // open-as and open-in-AI-CLI submenus too

    if (cmd <= 0) return;
    if (cmd >= (int)kStartCliBase) {
        size_t slot = (size_t)(cmd - (int)kStartCliBase) / kStartCliStride;
        bool pickFolder = (UINT)(cmd - (int)kStartCliBase) % kStartCliStride != 0;
        if (!cliProfiles.empty() && slot >= cliProfiles.size()) return;
        std::wstring profile = cliProfiles.empty() ? std::wstring() : cliProfiles[slot];
        // An empty folder is what OpenAiCliSession already falls back to the
        // user profile folder for, so that choice needs nothing here.
        std::wstring folder;
        if (pickFolder) {
            // Held over the dialog for the same reason as over the menu: it
            // pumps this app's timers while it's up, and a resync behind it
            // would re-assert the hub topmost over it (see
            // UpdateProjectListHud's guard).
            state->contextMenuOpen = true;
            bool chose = PickFolder(hud, folder);
            state->contextMenuOpen = false;
            if (!chose) {
                Log(L"hud new window menu: Start CLI as [%ls] -- no working directory chosen",
                    ProfileName(profile).c_str());
                return;
            }
        }
        OpenAiCliSession(folder,
                         pickFolder ? L"hud-new-window-button-ai-cli-chosen-folder"
                                    : L"hud-new-window-button-ai-cli",
                         profile);
        return;
    }
    if (cmd >= (int)kStartAsBase) {
        size_t slot = (size_t)(cmd - (int)kStartAsBase);
        if (profiles.empty() && slot == 0)
            OpenNewVSCodeWindow(AnyTrackedWindow(state), L"", L"hud-new-window-button");
        else if (slot < profiles.size())
            OpenNewVSCodeWindow(AnyTrackedWindow(state), L"", L"hud-new-window-button", profiles[slot]);
        return;
    }
    if (cmd >= (int)kOpenCliBase) {
        size_t i = (size_t)(cmd - (int)kOpenCliBase) / kOpenAsStride;
        size_t slot = (size_t)(cmd - (int)kOpenCliBase) % kOpenAsStride;
        if (i >= projects.size() || (!cliProfiles.empty() && slot >= cliProfiles.size())) return;
        OpenAiCliSession(projects[i].path,
                         i < favouriteCount ? L"hud-favourite-open-in-ai-cli" : L"hud-recent-open-in-ai-cli",
                         cliProfiles.empty() ? std::wstring() : cliProfiles[slot]);
        return;
    }
    if (cmd >= (int)kOpenAsBase) {
        size_t i = (size_t)(cmd - (int)kOpenAsBase) / kOpenAsStride;
        size_t slot = (size_t)(cmd - (int)kOpenAsBase) % kOpenAsStride;
        if (i >= projects.size() || (profiles.empty() ? slot != 0 : slot >= profiles.size())) return;
        OpenNewVSCodeWindow(AnyTrackedWindow(state), projects[i].path,
                            i < favouriteCount ? L"hud-favourite-open-as" : L"hud-recent-open-as",
                            profiles.empty() ? std::wstring() : profiles[slot]);
        return;
    }
    if (cmd >= (int)kOpenLastBase) {
        size_t i = (size_t)(cmd - (int)kOpenLastBase);
        if (i >= projects.size()) return;
        // Read again rather than carried over from building the menu: the
        // association can have moved while the menu was up (another window
        // opened the folder), and what the item promises is how the folder
        // was last opened now.
        const LastOpen last = LastOpenForFolder(projects[i].path);
        if (last.profile.empty()) {
            Log(L"%ls: [%ls] -> open as Last -- the folder no longer names an account",
                i < favouriteCount ? L"favourites" : L"recent", projects[i].label.c_str());
            return;
        }
        if (last.aiCli) {
            OpenAiCliSession(projects[i].path,
                             i < favouriteCount ? L"hud-favourite-open-cli-as-last"
                                                : L"hud-recent-open-cli-as-last",
                             last.profile);
        } else {
            OpenNewVSCodeWindow(AnyTrackedWindow(state), projects[i].path,
                                i < favouriteCount ? L"hud-favourite-open-as-last"
                                                   : L"hud-recent-open-as-last",
                                last.profile);
        }
        return;
    }
    if (cmd >= (int)kCopyPathBase) {
        bool explorer = cmd >= (int)kExplorerBase;
        size_t i = (size_t)(cmd - (int)(explorer ? kExplorerBase : kCopyPathBase));
        if (i >= projects.size()) return;
        Log(L"%ls: [%ls] -> %ls", i < favouriteCount ? L"favourites" : L"recent", projects[i].label.c_str(),
            explorer ? L"Open Directory in File Explorer" : L"Copy Directory Path");
        if (explorer) OpenPathInExplorer(projects[i].path);
        else CopyPathToClipboard(hud, projects[i].path);
        return;
    }
    if (cmd >= (int)kSetAliasBase) {
        bool clear = cmd >= (int)kClearAliasBase;
        size_t i = (size_t)(cmd - (int)(clear ? kClearAliasBase : kSetAliasBase));
        if (i >= projects.size()) return;
        const FavouriteProject& p = projects[i];
        if (clear) {
            Log(L"favourites: cleared alias [%ls] of [%ls]", p.label.c_str(), p.aliasKey.c_str());
            SetFavouriteAlias(p.path, p.aliasKey, L"");
        } else {
            BeginFavouriteAliasEdit(hud, state, p.path, p.label, p.aliasKey);
        }
        return;
    }
    size_t i = (size_t)(cmd - 1);
    if (i >= projects.size()) return;
    if (IsFavourite(projects[i].path)) RemoveFavourite(projects[i].path);
    else AddFavourite(projects[i].label, projects[i].path, projects[i].aliasKey);
}

// Shared cleanup for ending a DragReorder, called both from a real
// WM_LBUTTONUP and from WM_MOUSEMOVE's defensive check for a left button
// that's no longer physically down (see that check's comment).
static void EndReorderDrag(HWND hwnd, ProjectListHudState* state, int mouseX, int mouseY) {
    state->dragMode = ProjectListHudState::DragNone;
    state->pendingDragIndex = -1;
    state->reorderIndex = -1;
    if (GetCapture() == hwnd) ReleaseCapture();
    std::vector<std::wstring> order;
    order.reserve(state->entries.size());
    for (const ProjectListHudEntry& e : state->entries) order.push_back(e.aliasKey);
    state->manualOrder = order;
    SaveHubItemOrder(order, true); // every open project is a hub item, loading ones included
    if (state->dragGhost) ShowWindow(state->dragGhost, SW_HIDE);
    RenderProjectListHud(hwnd, state);
    SetCursor(LoadCursorW(nullptr, ProjectListCursorForPoint(state, mouseX, mouseY)));
    SyncItemTooltip(hwnd, state);
}

// Shared cleanup for ending a DragMove/DragResizeLeft/DragResizeRight, same
// two call sites as EndReorderDrag above.
static void EndMoveResizeDrag(HWND hwnd, ProjectListHudState* state, int mouseX, int mouseY) {
    state->dragMode = ProjectListHudState::DragNone;
    if (GetCapture() == hwnd) ReleaseCapture();
    if (state->manualPosition) SaveHudPlacement(PlacementKey(state), state->x, state->manualItemWidth);
    SetCursor(LoadCursorW(nullptr, ProjectListCursorForPoint(state, mouseX, mouseY)));
    SyncItemTooltip(hwnd, state);
}

// Shows the shared tooltip popup carrying `text`, left-aligned with
// `anchor` (a screen rect -- the hovered ring group or item) and just above
// it, on `source`'s behalf. Empty `text` hides it, but only if `source` is
// what's currently showing: the rings' strip and the HUD track their own
// hovers in separate windows, so neither may take the popup away from the
// other.
static void ShowHudTooltip(ProjectListHudState* state, ProjectListHudState::TooltipSource source,
                           const std::wstring& text, const RECT& anchor) {
    if (!state || !state->hudTooltip) return;
    if (text.empty()) {
        if (state->hudTooltipSource != source) return;
        ShowWindow(state->hudTooltip, SW_HIDE);
        state->hudTooltipSource = ProjectListHudState::TooltipNone;
        state->hudTooltipText.clear();
        return;
    }
    if (source == state->hudTooltipSource && text == state->hudTooltipText &&
        EqualRect(&anchor, &state->hudTooltipAnchor)) {
        return;
    }
    state->hudTooltipText = text;

    if (!state->hudTooltipFont || state->hudTooltipFontSize != state->fontSize) {
        if (state->hudTooltipFont) DeleteObject(state->hudTooltipFont);
        state->hudTooltipFontSize = state->fontSize;
        state->hudTooltipFont = CreateHudFont(state->fontSize, FW_NORMAL);
    }
    HDC dc = GetDC(nullptr);
    HFONT oldFont = (HFONT)SelectObject(dc, state->hudTooltipFont);
    RECT textRect = {0, 0, 0, 0};
    DrawTextW(dc, state->hudTooltipText.c_str(), (int)state->hudTooltipText.size(), &textRect,
              DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, oldFont);
    ReleaseDC(nullptr, dc);
    int w = textRect.right + 2 * kHudTooltipPadX, h = textRect.bottom + 2 * kHudTooltipPadY;
    int x = std::max((int)state->dockRect.left, std::min((int)anchor.left, (int)state->dockRect.right - w));
    int y = anchor.top - h - kHudTooltipGap;
    SetWindowPos(state->hudTooltip, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(state->hudTooltip, nullptr, TRUE);
    state->hudTooltipSource = source;
    state->hudTooltipAnchor = anchor;
}

// Shows the hovered usage ring group's tooltip just above it and keeps its
// text current; hides it once no ring group is hovered.
static void SyncUsageTooltip(HWND hud, ProjectListHudState* state) {
    (void)hud; // the rings live in their own window, state->usageStrip
    if (!state) return;
    int ring = state->usageStrip && IsWindowVisible(state->usageStrip) ? state->usageHoverRing : -1;
    if (ring < 0 || ring >= (int)state->usageRings.size() || ring >= (int)state->usageRingRects.size()) {
        ShowHudTooltip(state, ProjectListHudState::TooltipRing, L"", RECT{});
        return;
    }
    RECT strip;
    GetWindowRect(state->usageStrip, &strip);
    const RECT& r = state->usageRingRects[ring];
    RECT anchor = {strip.left + r.left, strip.top + r.top, strip.left + r.right, strip.top + r.bottom};
    ShowHudTooltip(state, ProjectListHudState::TooltipRing, state->usageRings[ring].tooltip, anchor);
}

// The tooltip popup: GWLP_USERDATA is the HUD's state, whose
// hudTooltipText/hudTooltipFont it paints. Never takes the mouse.
static LRESULT CALLBACK HudTooltipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            const ProjectListHudState* state = (const ProjectListHudState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HBRUSH bg = CreateSolidBrush(kHudTooltipBackColor), border = CreateSolidBrush(kHudTooltipBorderColor);
            FillRect(dc, &rc, bg);
            FrameRect(dc, &rc, border);
            DeleteObject(bg);
            DeleteObject(border);
            if (state && state->hudTooltipFont) {
                HFONT oldFont = (HFONT)SelectObject(dc, state->hudTooltipFont);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, kHudTooltipTextColor);
                RECT textRect = {kHudTooltipPadX, kHudTooltipPadY, rc.right - kHudTooltipPadX,
                                 rc.bottom - kHudTooltipPadY};
                DrawTextW(dc, state->hudTooltipText.c_str(), (int)state->hudTooltipText.size(), &textRect,
                          DT_NOPREFIX);
                SelectObject(dc, oldFont);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// The usage rings' strip: GWLP_USERDATA is the HUD's state. Hovering a ring
// group shows its tooltip; clicks do nothing.
static LRESULT CALLBACK UsageStripWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!state) break;
            int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam), hit = -1;
            for (size_t j = 0; j < state->usageRingRects.size(); j++) {
                const RECT& r = state->usageRingRects[j];
                if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) hit = (int)j;
            }
            if (hit != state->usageHoverRing) {
                state->usageHoverRing = hit;
                SyncUsageTooltip(hwnd, state);
            }
            if (!state->usageTrackingMouseLeave) {
                TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
                state->usageTrackingMouseLeave = TrackMouseEvent(&tme) != 0;
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (!state) break;
            state->usageTrackingMouseLeave = false;
            state->usageHoverRing = -1;
            SyncUsageTooltip(hwnd, state);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK ProjectListHudWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    // Explorer restarted (crash, or killed by hand): every AppBar
    // registration died with it, so register again and reclaim the band.
    static const UINT taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == taskbarCreatedMsg && state && state->docked) {
        RegisterAppBar(hwnd);
        RefreshDockRect(hwnd, state);
        RelayoutDocked(hwnd, state);
        return 0;
    }

    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!state) break;
            int mouseX = GET_X_LPARAM(lParam);
            int mouseY = GET_Y_LPARAM(lParam);

            // Some touchpads' "tap twice and drag" gesture leaves the
            // logical left button down (continuing to feed mouse-move
            // messages to whoever holds capture) past the finger's actual
            // lift, only truly releasing on a later confirming tap -- so a
            // drag started that way never got a WM_LBUTTONUP and looked
            // stuck until the user clicked again. Checking the *real*
            // hardware button state here ends the drag as soon as it's
            // actually released, regardless of whether a matching
            // WM_LBUTTONUP message ever shows up.
            if (state->dragMode != ProjectListHudState::DragNone && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                if (state->dragMode == ProjectListHudState::DragReorder) {
                    EndReorderDrag(hwnd, state, mouseX, mouseY);
                } else {
                    EndMoveResizeDrag(hwnd, state, mouseX, mouseY);
                }
                return 0;
            }

            // Promote a pending plain-left-click on an item into a
            // reorder-drag once the cursor has moved far enough to
            // disambiguate it from a plain click (which activates the
            // window on release instead -- see WM_LBUTTONUP).
            if (state->dragMode == ProjectListHudState::DragNone &&
                state->pendingDragIndex >= 0) {
                POINT pt;
                GetCursorPos(&pt);
                if (abs(pt.x - state->dragStart.x) >= kReorderDragThreshold ||
                    abs(pt.y - state->dragStart.y) >= kReorderDragThreshold) {
                    state->dragMode = ProjectListHudState::DragReorder;
                    state->reorderIndex = state->pendingDragIndex;
                    const RECT& item = state->itemRects[state->reorderIndex];
                    state->reorderGrabOffset = {mouseX - item.left, mouseY - item.top};
                    state->reorderCursorClient = {mouseX, mouseY};
                    SetCapture(hwnd);
                    RenderProjectListHud(hwnd, state); // show the now-empty original slot immediately
                    PaintDragGhost(state); // paints + positions the floating item for the first time
                    SyncItemTooltip(hwnd, state); // a drag has nothing to do with reading a label
                }
            }

            if (state->dragMode == ProjectListHudState::DragReorder) {
                state->reorderCursorClient = {mouseX, mouseY};
                int candidate = ProjectListDragCandidate(state, mouseX);
                if (candidate >= 0 && candidate < (int)state->entries.size() && candidate != state->reorderIndex) {
                    ProjectListHudEntry dragged = state->entries[state->reorderIndex];
                    state->entries.erase(state->entries.begin() + state->reorderIndex);
                    state->entries.insert(state->entries.begin() + candidate, dragged);
                    state->reorderIndex = candidate;
                    RebuildItemRects(state);
                    RenderProjectListHud(hwnd, state); // only repaint the (expensive, full-bitmap) main
                                                        // grid when the arrangement actually changed
                }
                // Cheap every frame: just repositions the already-painted
                // ghost (see MoveDragGhost/PaintDragGhost's comments for
                // why repainting on every mouse-move visibly lagged behind
                // fast cursor movement).
                MoveDragGhost(state);
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return 0;
            }

            if (state->dragMode != ProjectListHudState::DragNone) {
                // Pinned to the band: sideways only, never out of it.
                POINT pt;
                GetCursorPos(&pt);
                int dx = pt.x - state->dragStart.x;
                int left = state->dragStartRect.left;
                int right = state->dragStartRect.right;
                const RECT& d = state->dockRect;
                state->manualPosition = true;
                if (state->dragMode == ProjectListHudState::DragMove) {
                    int w = right - left;
                    left = ClampInt(left + dx, d.left, HudRightLimit(state) - w);
                    right = left + w;
                } else {
                    if (state->dragMode == ProjectListHudState::DragResizeLeft) {
                        left = std::max(std::min(left + dx, right - kProjectListMinWidth), (int)d.left);
                    } else {
                        right = std::min(std::max(right + dx, left + kProjectListMinWidth), HudRightLimit(state));
                    }
                    state->manualWidth = true;
                }

                int newWidth = right - left;
                bool sizeChanged = newWidth != state->width;
                state->x = left;
                state->width = newWidth;
                // Cache what per-item width this drag corresponds to *right
                // now* (entries.size() is fixed for the duration of a single
                // drag) -- this, not state->width, is what gets remembered on
                // WM_LBUTTONUP.
                size_t n = state->entries.size();
                int buttonReserve = ActionButtonsReserve(state);
                state->manualItemWidth =
                    n > 0 ? std::max(1, (newWidth - buttonReserve - (int)(n - 1) * kProjectListGap) / (int)n)
                          : newWidth;
                if (sizeChanged) {
                    RebuildItemRects(state);
                    RenderProjectListHud(hwnd, state);
                }
                PositionProjectListHud(hwnd, state);
                SetCursor(LoadCursorW(nullptr, state->dragMode == ProjectListHudState::DragMove ? IDC_SIZEALL : IDC_SIZEWE));
                return 0;
            }

            // Re-evaluated on every move rather than once on entry: the
            // flyout can open or close while the cursor sits on the HUD.
            // Cheap -- one GetForegroundWindow and one GetClassNameW.
            bool flyoutUp = ForegroundIsTaskbarFlyout();
            SetHudClickActivates(hwnd, state, flyoutUp);

            int hoverIndex = ProjectListHitTest(state, mouseX, mouseY);
            if (hoverIndex != state->hoverIndex) {
                state->hoverIndex = hoverIndex;
                RenderProjectListHud(hwnd, state);
                // The highest-risk activation path in the app: one mouse
                // sweep across the strip crosses every item and asks to
                // activate each in turn, which is exactly the shape that
                // leaves a row of VS Code windows highlighted in the
                // taskbar (see focus_trace.h). Tagged distinctly so the log
                // shows that immediately.
                //
                // Not attempted at all while a taskbar flyout is up: hover
                // has no click to dismiss it with, so every one of these
                // would be refused (see ForegroundIsTaskbarFlyout) -- a
                // sweep would just be a burst of denials. Clicking still
                // works, via SetHudClickActivates.
                if (state->activateOnHover && hoverIndex >= 0) {
                    if (flyoutUp) Log(L"hud-hover: skipped index=%d -- a taskbar flyout holds the foreground", hoverIndex);
                    else ActivateProjectListItem(state, hoverIndex, L"hud-hover");
                }
            }
            SyncItemTooltip(hwnd, state);
            SetCursor(LoadCursorW(nullptr, ProjectListCursorForPoint(state, mouseX, mouseY)));
            if (!state->trackingMouseLeave) {
                TRACKMOUSEEVENT tme = {};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                state->trackingMouseLeave = TrackMouseEvent(&tme) != 0;
            }
            return 0;
        }
        case WM_LBUTTONDOWN:
            // Plain left-click activates on release (see WM_LBUTTONUP)
            // without needing anything at button-down time, unless it turns
            // into a reorder-drag once the cursor moves far enough (see
            // WM_MOUSEMOVE's promotion check) -- so for now just remember
            // which item (if any) was under the cursor, and where, without
            // committing to anything yet. Ctrl+left-click instead starts a
            // slide/resize drag immediately (plain right-click being the
            // context menu, see WM_RBUTTONUP).
            if (state && (GetKeyState(VK_CONTROL) & 0x8000)) {
                state->dragMode = ProjectListDragModeForPoint(state, GET_X_LPARAM(lParam));
                GetCursorPos(&state->dragStart);
                GetWindowRect(hwnd, &state->dragStartRect);
                SetCapture(hwnd);
                SyncItemTooltip(hwnd, state);
                SetCursor(LoadCursorW(nullptr, state->dragMode == ProjectListHudState::DragMove ? IDC_SIZEALL : IDC_SIZEWE));
            } else if (state) {
                // The action buttons (hit-tested as sentinel indices from
                // entries.size() up, see ProjectListHitTest) are deliberately
                // excluded here: they're fixed at the end and never
                // reorder-draggable, so they need no pending-drag tracking --
                // their clicks are handled entirely on WM_LBUTTONUP via
                // hoverIndex, same as a plain item click.
                int index = ProjectListHitTest(state, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                // A loading entry's rawLabel may still change (see
                // ProjectListHudEntry::loading) -- not draggable into a
                // reorder that a later relabel would silently orphan.
                // Plain click-to-activate on release still works either way,
                // since that only needs hoverIndex, not pendingDragIndex.
                if (index >= 0 && index < (int)state->entries.size() && !state->entries[index].loading) {
                    state->pendingDragIndex = index;
                    GetCursorPos(&state->dragStart);
                }
            }
            return 0;
        case WM_LBUTTONUP:
            // The activation SetHudClickActivates allowed has already
            // happened, at button-down -- nothing left for the style to do.
            SetHudClickActivates(hwnd, state, false);
            if (state && state->dragMode == ProjectListHudState::DragReorder) {
                EndReorderDrag(hwnd, state, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
            if (state && state->dragMode != ProjectListHudState::DragNone) {
                EndMoveResizeDrag(hwnd, state, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
            if (state) state->pendingDragIndex = -1;
            if (state && state->hoverIndex >= 0 && state->hoverIndex < (int)state->entries.size()) {
                ActivateProjectListItem(state, state->hoverIndex, L"hud-click");
                EndProjectListHoverFocus(state, false);
            } else if (state) {
                switch (ActionButtonForIndex(state, state->hoverIndex)) {
                    case HudActionNewWindow: {
                        POINT screenPt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                        ClientToScreen(hwnd, &screenPt);
                        ShowNewWindowButtonMenu(hwnd, state, screenPt);
                        break;
                    }
                    case HudActionMinimizeAll:
                        EndProjectListHoverFocus(state, false);
                        MinimizeAllVSCodeWindows(state);
                        break;
                    case HudActionCloseAll:
                        EndProjectListHoverFocus(state, false);
                        CloseAllVSCodeWindows(hwnd, state);
                        break;
                }
            }
            return 0;
        case WM_RBUTTONUP:
            if (state) {
                int index = ProjectListHitTest(state, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                if (index >= 0 && index < (int)state->entries.size()) {
                    POINT screenPt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    ClientToScreen(hwnd, &screenPt);
                    // The item itself is what the alias box and the note
                    // popover anchor to (see ShowItemContextMenu).
                    RECT anchor = {state->x, state->y, state->x + 1, state->y + 1};
                    if (index < (int)state->itemRects.size()) {
                        const RECT& item = state->itemRects[index];
                        anchor = {state->x + item.left, state->y + item.top, state->x + item.right,
                                  state->y + item.bottom};
                    }
                    ShowItemContextMenu(hwnd, state, index, state->entries[index], screenPt, anchor);
                }
            }
            return 0;
        case WM_DISPLAYCHANGE:
            if (!state) return 0;
            ApplyScenarioForCurrentMonitors(state);
            if (state->docked) {
                // The shell also sends ABN_POSCHANGED for this, but the
                // band's monitor may have changed size under us either way.
                RefreshDockRect(hwnd, state);
                RelayoutDocked(hwnd, state);
            }
            return 0;
        case WM_TIMER:
            if (wParam == kItemTooltipTimerId && state) {
                KillTimer(hwnd, kItemTooltipTimerId);
                state->itemTooltipPending = false;
                SyncItemTooltip(hwnd, state, true);
                return 0;
            }
            if (wParam == kClaudePulseTimerId && state) {
                RenderProjectListHud(hwnd, state);
                bool ringPulsing = std::any_of(state->usageRings.begin(), state->usageRings.end(),
                                               [](const ProjectListHudUsageRing& r) { return r.unavailable; });
                if (ringPulsing) SyncUsageStrip(hwnd, state);
            }
            return 0;
        case WM_MOUSELEAVE:
            SetHudClickActivates(hwnd, state, false);
            if (state) {
                if (state->dragMode != ProjectListHudState::DragNone) return 0;
                state->trackingMouseLeave = false;
                if (state->hoverIndex != -1) {
                    state->hoverIndex = -1;
                    RenderProjectListHud(hwnd, state);
                    SyncItemTooltip(hwnd, state);
                }
                EndProjectListHoverFocus(state, true);
            }
            return 0;
        case WM_SETCURSOR:
            if (state && LOWORD(lParam) == HTCLIENT) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                SetCursor(LoadCursorW(nullptr, ProjectListCursorForPoint(state, pt.x, pt.y)));
                return TRUE;
            }
            break;
        case WM_CAPTURECHANGED:
            // If this interrupts an in-progress reorder-drag (e.g. another
            // app steals capture), state->entries is left in whatever
            // mid-drag arrangement it had reached -- not yet in manualOrder,
            // so the next regular sync reapplies the last dropped order and
            // self-corrects the visual back to it.
            if (state) {
                state->dragMode = ProjectListHudState::DragNone;
                state->pendingDragIndex = -1;
                state->reorderIndex = -1;
                if (state->dragGhost) ShowWindow(state->dragGhost, SW_HIDE);
            }
            return 0;
        case kAppBarCallbackMsg:
            if (!state || !state->docked) return 0;
            if (wParam == ABN_POSCHANGED) {
                // Taskbar moved/resized/auto-hide toggled, or another
                // AppBar came or went -- renegotiate the band.
                RefreshDockRect(hwnd, state);
                RelayoutDocked(hwnd, state);
            } else if (wParam == ABN_FULLSCREENAPP) {
                bool open = lParam != 0;
                // The shell also reports clicking the bare desktop as a
                // fullscreen app opening (the desktop window covers the
                // whole monitor) -- hiding the HUD for that would make it
                // vanish every time the user clicks their wallpaper.
                if (open) {
                    wchar_t cls[64] = {};
                    GetClassNameW(GetForegroundWindow(), cls, 64);
                    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return 0;
                }
                if (open == state->fullscreenAppOpen) return 0;
                state->fullscreenAppOpen = open;
                Log(L"hud: fullscreen app %ls -- docked HUD %ls", open ? L"opened" : L"closed",
                    open ? L"hidden" : L"restored");
                SyncBackdrop(hwnd, state);
                if (open) {
                    state->visibleBeforeFullscreen = IsWindowVisible(hwnd) != FALSE;
                    ShowWindow(hwnd, SW_HIDE);
                    SyncUsageStrip(hwnd, state);
                } else if (state->visibleBeforeFullscreen && !state->entries.empty()) {
                    FitIntoDock(state);
                    RenderProjectListHud(hwnd, state);
                    PositionProjectListHud(hwnd, state);
                }
            }
            return 0;
        case WM_ACTIVATE:
            // Part of the AppBar protocol. (ABM_WINDOWPOSCHANGED, its
            // WM_WINDOWPOSCHANGED counterpart, is deliberately not sent:
            // it only matters for auto-hide AppBars, and this window
            // re-asserts its z-order via SetWindowPos on every sync and
            // every frame of a drag -- a cross-process call to Explorer
            // each time, for nothing.)
            if (state && state->docked) {
                APPBARDATA abd = {};
                abd.cbSize = sizeof(abd);
                abd.hWnd = hwnd;
                SHAppBarMessage(ABM_ACTIVATE, &abd);
            }
            break;
        case WM_DESTROY:
            // A still-registered AppBar would leave its band reserved --
            // an empty strip that maximized windows keep stopping above.
            if (state && state->docked) UnregisterAppBar(hwnd);
            break;
        case WM_NCDESTROY:
            if (state && state->noteWindow) DestroyWindow(state->noteWindow);
            if (state && state->dragGhost) DestroyWindow(state->dragGhost);
            if (state && state->hudTooltip) DestroyWindow(state->hudTooltip);
            if (state && state->usageStrip) DestroyWindow(state->usageStrip);
            if (state && state->hudTooltipFont) DeleteObject(state->hudTooltipFont);
            if (state && state->backdrop) DestroyWindow(state->backdrop);
            delete state;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void RegisterProjectListHudClass(HINSTANCE hInstance) {
    static bool registered = false;
    if (registered) return;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = ProjectListHudWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kProjectListHudClassName;
    RegisterClassW(&wc);
    registered = true;
}

// The drag-ghost window is purely decorative (PaintDragGhost/MoveDragGhost
// paint and reposition it, nothing ever needs to handle input on it --
// mouse capture stays on the main HUD window for the whole drag, see
// WM_MOUSEMOVE), so DefWindowProcW
// is all it needs.
static const wchar_t* kProjectListGhostClassName = L"VSCodeBorderProjectListGhostWndClass";

static void RegisterProjectListGhostClass(HINSTANCE hInstance) {
    static bool registered = false;
    if (registered) return;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hInstance;
    wc.lpszClassName = kProjectListGhostClassName;
    RegisterClassW(&wc);
    registered = true;
}

HWND CreateProjectListHud(HINSTANCE hInstance) {
    RegisterProjectListHudClass(hInstance);
    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kProjectListHudClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) return nullptr;
    ProjectListHudState* state = new ProjectListHudState();
    // The order the hub was last in, so the items appear where the user left
    // them rather than in whatever order their windows happen to be tracked
    // in on this run (see hub_items.h).
    state->manualOrder = SavedHubItemOrder();
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)state);
    // Establishes the initial scenarioKey and, if this monitor scenario has
    // a remembered placement, pre-sets manualPosition/manualWidth from it
    // so the very first UpdateProjectListHud call (once real entries show
    // up) uses it instead of auto-anchoring.
    ApplyScenarioForCurrentMonitors(state);

    // Created hidden up front (rather than lazily per-drag) to keep drag
    // start/end cheap -- just shown/positioned/painted for the duration of
    // a DragReorder. WS_EX_TRANSPARENT since it's purely visual: mouse
    // capture stays on `hwnd` for the whole drag regardless of what's on
    // top of it on screen. Deliberately NOT owned by `hwnd` (nullptr parent,
    // not hwnd): Windows couples an owned window's z-order to its owner in
    // a way that silently overrode this window's own HWND_TOPMOST requests
    // -- SetWindowPos kept reporting success and landing at the requested
    // rect, but WindowFromPoint at that exact rect still resolved to the
    // (owner) HUD window, i.e. the HUD was painting over this one despite
    // "winning" every individual z-order call. A fully independent
    // top-level window has no such coupling.
    RegisterProjectListGhostClass(hInstance);
    state->backdrop = CreateTaskbarBackdrop(hInstance);
    state->dragGhost = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kProjectListGhostClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInstance, nullptr);

    // Drawn by hand rather than with a common-controls tooltip: without a
    // manifest this exe gets comctl32 5.82, whose tooltip crashed the app
    // here. Not owned by `hwnd`, for the same reason as the drag ghost.
    WNDCLASSW tipClass = {};
    tipClass.lpfnWndProc = HudTooltipWndProc;
    tipClass.hInstance = hInstance;
    tipClass.lpszClassName = kHudTooltipClassName;
    RegisterClassW(&tipClass);
    state->hudTooltip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                          kHudTooltipClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                          hInstance, nullptr);
    if (state->hudTooltip) {
        SetWindowLongPtrW(state->hudTooltip, GWLP_USERDATA, (LONG_PTR)state);
    } else {
        LogWarn(L"hud: couldn't create the usage rings' tooltip, lastError=%lu", GetLastError());
    }

    // Its own window rather than part of the HUD, so it stays at the band's
    // right end wherever the HUD is slid to.
    WNDCLASSW stripClass = {};
    stripClass.lpfnWndProc = UsageStripWndProc;
    stripClass.hInstance = hInstance;
    stripClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    stripClass.lpszClassName = kUsageStripClassName;
    RegisterClassW(&stripClass);
    state->usageStrip = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                        kUsageStripClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hInstance,
                                        nullptr);
    if (state->usageStrip) {
        SetWindowLongPtrW(state->usageStrip, GWLP_USERDATA, (LONG_PTR)state);
    } else {
        LogWarn(L"hud: couldn't create the usage rings' window, lastError=%lu", GetLastError());
    }

    return hwnd;
}

// Fills a 5-point star, centered at (cx, cy) with the given outer radius,
// into `pixels` -- rasterized via ray-casting point-in-polygon against the
// star's 10 vertices (5 outer, 5 inner, alternating), rather than drawn as
// a text glyph. Raw GDI's Segoe UI -- the exact font/params DrawHudItem
// uses, via BlendTextIntoPixels's DrawTextW -- has no star glyph at all
// (verified with GetGlyphIndicesW against U+2605/2606/2B50, all reported
// missing); DrawTextW doesn't do the Uniscribe-style font-fallback that'd
// otherwise paper over that, so it would render as a tofu box. Hand
// rasterizing sidesteps needing any particular font to have the glyph.
static void FillStar(UINT32* pixels, int width, int height, int cx, int cy, int outerRadius, UINT32 colorPx) {
    const double kPi = 3.14159265358979323846;
    double vx[10], vy[10];
    for (int i = 0; i < 10; i++) {
        double angle = -kPi / 2 + i * kPi / 5; // vertex 0 points straight up
        double r = (i % 2 == 0) ? outerRadius : outerRadius * 0.42; // inner points ~42% of outer
        vx[i] = cx + r * cos(angle);
        vy[i] = cy + r * sin(angle);
    }
    int top = std::max(0, cy - outerRadius), bottom = std::min(height, cy + outerRadius + 1);
    int left = std::max(0, cx - outerRadius), right = std::min(width, cx + outerRadius + 1);
    for (int py = top; py < bottom; py++) {
        double sy = py + 0.5;
        for (int px = left; px < right; px++) {
            double sx = px + 0.5;
            bool inside = false;
            for (int i = 0, j = 9; i < 10; j = i++) {
                if (((vy[i] > sy) != (vy[j] > sy)) &&
                    (sx < (vx[j] - vx[i]) * (sy - vy[i]) / (vy[j] - vy[i]) + vx[i])) {
                    inside = !inside;
                }
            }
            if (inside) pixels[py * width + px] = colorPx;
        }
    }
}

// Horizontal padding between an item's edge and its label text -- on the
// left only for an item without the favourites star marker, which reserves
// kFavouriteMarkerLeftPad instead.
static const int kHudItemPaddingX = 12;

// Left margin (from item.left) reserved for the favourites star marker,
// including the gap before the label text -- see DrawFavouriteMarker.
static const int kFavouriteMarkerLeftPad = 19;

// Draws the favourites star marker at an item's left edge, vertically
// centered -- a filled gold star with a 1px auto-contrast border (same
// ContrastTextColor logic as the Claude status indicator's border, since
// the chip's background color is user-configurable and a fixed fill can
// end up low-contrast against it otherwise).
static void DrawFavouriteMarker(UINT32* pixels, int width, int height, const RECT& item, COLORREF chipBaseColor) {
    const int kMargin = 3, kBorderRadius = 6, kFillRadius = 5;
    int cx = (int)item.left + kMargin + kBorderRadius;
    int cy = (int)(item.top + item.bottom) / 2;
    COLORREF borderColor = ContrastTextColor(chipBaseColor);
    UINT32 borderPx = (UINT32(255) << 24) | (UINT32(GetRValue(borderColor)) << 16) |
                      (UINT32(GetGValue(borderColor)) << 8) | UINT32(GetBValue(borderColor));
    const UINT32 kFillColorPx = (UINT32(255) << 24) | (UINT32(255) << 16) | (UINT32(199) << 8) | UINT32(44); // gold
    FillStar(pixels, width, height, cx, cy, kBorderRadius, borderPx);
    FillStar(pixels, width, height, cx, cy, kFillRadius, kFillColorPx);
}

// What an item actually shows: its label, with a terminal prompt in front
// for a hub-launched AI CLI terminal (see ProjectListHudEntry::aiTerminal).
// The label itself is left alone -- it keys the item's alias, its drag
// order and its favourite, and all three belong to the project, which the
// terminal shares with the VS Code window on the same folder.
static std::wstring ItemDisplayText(const ProjectListHudEntry& entry) {
    return entry.aiTerminal ? L"\u276f " + entry.label : entry.label;
}

// How much further right an entry's label starts, to make room for the
// profile's icon in front of it (ProjectListHudEntry::profile).
static int LabelIconsTextShift(const ProjectListHudEntry& entry) {
    return entry.showProfileIcon ? kProfileIconSize + kProfileIconGap : 0;
}

// Shows the hovered item's label in full, just above it, for the items whose
// chip can't fit it -- the HUD gives every item the same width, so a long
// project name is drawn cut off with an ellipsis (see BlendTextIntoPixels's
// DT_END_ELLIPSIS) and the tooltip is the only way to read the rest. An item
// whose label is drawn in full gets none, since it would only repeat what's
// already on screen a few pixels below. Hidden outright while a drag, a
// context menu or the alias edit box is up.
static void SyncItemTooltip(HWND hud, ProjectListHudState* state, bool afterDelay) {
    if (!state) return;
    auto hide = [&] {
        if (state->itemTooltipPending) {
            KillTimer(hud, kItemTooltipTimerId);
            state->itemTooltipPending = false;
        }
        ShowHudTooltip(state, ProjectListHudState::TooltipItem, L"", RECT{});
    };
    int index = state->hoverIndex;
    bool busy = state->dragMode != ProjectListHudState::DragNone || state->contextMenuOpen ||
                state->editControl != nullptr;
    if (busy || !IsWindowVisible(hud) || index < 0 || index >= (int)state->entries.size() ||
        index >= (int)state->itemRects.size()) {
        hide();
        return;
    }
    const ProjectListHudEntry& entry = state->entries[index];
    const RECT& item = state->itemRects[index];
    // The same left/right reserves and font DrawHudItem gives the label, so
    // this tells a truncated label from a whole one exactly as drawn.
    int leftTextPad = (EntryIsFavourite(entry) && !entry.loading) ? kFavouriteMarkerLeftPad : kHudItemPaddingX;
    int available = (int)(item.right - item.left) - leftTextPad - LabelIconsTextShift(entry) - kHudItemPaddingX;
    HDC dc = GetDC(nullptr);
    HFONT font = CreateHudFont(state->fontSize, FW_SEMIBOLD);
    HFONT oldFont = (HFONT)SelectObject(dc, font);
    SIZE textSz = {0, 0};
    std::wstring displayText = ItemDisplayText(entry);
    GetTextExtentPoint32W(dc, displayText.c_str(), (int)displayText.size(), &textSz);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    ReleaseDC(nullptr, dc);
    if (textSz.cx <= available) {
        hide();
        return;
    }
    // A first tooltip waits for the cursor to settle, so that sweeping
    // along the strip -- which crosses every item in turn -- doesn't flash
    // one popup per item on the way past. Once one is up, moving on to
    // another item swaps it straight away, the way Windows' own tooltips do.
    if (!afterDelay && state->hudTooltipSource != ProjectListHudState::TooltipItem) {
        if (!state->itemTooltipPending || state->itemTooltipPendingIndex != index) {
            state->itemTooltipPending = SetTimer(hud, kItemTooltipTimerId, kItemTooltipDelayMs, nullptr) != 0;
            state->itemTooltipPendingIndex = index;
        }
        return;
    }
    if (state->itemTooltipPending) {
        KillTimer(hud, kItemTooltipTimerId);
        state->itemTooltipPending = false;
    }
    RECT hudRect;
    GetWindowRect(hud, &hudRect);
    RECT itemScreen = {hudRect.left + item.left, hudRect.top + item.top, hudRect.left + item.right,
                       hudRect.top + item.bottom};
    ShowHudTooltip(state, ProjectListHudState::TooltipItem, displayText, itemScreen);
}

// Draws one entry's chip (background + label text, alpha-blended by
// `opacity`) into `pixels` at `item`. `item` may fall partly or entirely
// outside [0,width)x[0,height) -- used for the floating dragged item
// during DragReorder, which follows the cursor freely -- so bounds are
// clamped explicitly (BlendTextIntoPixels already does its own clamping
// internally).
static void DrawHudItem(HDC screenDC, UINT32* pixels, int width, int height, int rowHeight,
                        const ProjectListHudEntry& entry, const RECT& item, bool highlighted, int opacity,
                        bool isFavourite, bool labelTextColorAuto, COLORREF labelTextColor, HFONT font,
                        COLORREF claudeColorWorking, COLORREF claudeColorAttention,
                        COLORREF claudeColorWaiting, bool claudeBorderColorAuto, COLORREF claudeBorderColor) {
    const int paddingX = kHudItemPaddingX;
    // A loading item's star (if it's a favourite) is suppressed below --
    // its folder path may still change, so whether it's a favourite isn't
    // settled yet.
    bool showFavouriteMarker = isFavourite && !entry.loading;
    int leftTextPad = showFavouriteMarker ? kFavouriteMarkerLeftPad : paddingX;
    int itemWidth = item.right - item.left;
    COLORREF color = entry.color;
    BYTE r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
    if (highlighted) {
        r = (BYTE)std::min(255, (int)r + 32);
        g = (BYTE)std::min(255, (int)g + 32);
        b = (BYTE)std::min(255, (int)b + 32);
    }
    COLORREF chipColor = RGB(r, g, b);
    UINT32 chipPx = (UINT32(255) << 24) | (UINT32(r) << 16) | (UINT32(g) << 8) | UINT32(b);

    // Loading fill: the item's own color on the left fading, on a 115deg
    // diagonal, into grey on the right (see the reddit-ads preview's
    // "Variant B") -- computed once per item as a projection onto the
    // gradient direction, normalized so 0.0/1.0 land exactly on the box's
    // two extreme corners along that direction (the same convention CSS's
    // linear-gradient uses), then reused below both to fill the chip and
    // to color the spinner dots' local background so they blend correctly
    // wherever they land on the gradient.
    const double kPi = 3.14159265358979323846;
    const double kLoadingAngleRad = 115.0 * kPi / 180.0;
    const double kLoadingGradDx = sin(kLoadingAngleRad), kLoadingGradDy = -cos(kLoadingAngleRad);
    const double kLoadingBandStart = 0.30, kLoadingBandEnd = 0.70;
    BYTE loadingGrey = (BYTE)(highlighted ? 160 : 128);
    double loadingCorners[4][2] = {
        {0.0, 0.0}, {(double)itemWidth, 0.0}, {0.0, (double)(item.bottom - item.top)},
        {(double)itemWidth, (double)(item.bottom - item.top)},
    };
    double loadingMinProj = 1e18, loadingMaxProj = -1e18;
    for (auto& c : loadingCorners) {
        double p = c[0] * kLoadingGradDx + c[1] * kLoadingGradDy;
        loadingMinProj = std::min(loadingMinProj, p);
        loadingMaxProj = std::max(loadingMaxProj, p);
    }
    double loadingSpan = loadingMaxProj - loadingMinProj;
    auto LoadingColorAt = [&](int absCol, int absRow) -> UINT32 {
        double px = absCol - item.left, py = absRow - item.top;
        double proj = px * kLoadingGradDx + py * kLoadingGradDy;
        double t = loadingSpan > 1e-6 ? (proj - loadingMinProj) / loadingSpan : 0.0;
        t = std::max(0.0, std::min(1.0, t));
        BYTE fr, fg, fb;
        if (t <= kLoadingBandStart) {
            fr = r; fg = g; fb = b;
        } else if (t >= kLoadingBandEnd) {
            fr = fg = fb = loadingGrey;
        } else {
            double lt = (t - kLoadingBandStart) / (kLoadingBandEnd - kLoadingBandStart);
            fr = (BYTE)(r + (loadingGrey - (int)r) * lt);
            fg = (BYTE)(g + (loadingGrey - (int)g) * lt);
            fb = (BYTE)(b + (loadingGrey - (int)b) * lt);
        }
        return (UINT32(fr) << 16) | (UINT32(fg) << 8) | UINT32(fb);
    };

    int rowStart = std::max((int)item.top, 0), rowEnd = std::min((int)item.bottom, height);
    int colStart = std::max((int)item.left, 0), colEnd = std::min((int)item.right, width);
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = colStart; col < colEnd; col++) {
            pixels[row * width + col] = entry.loading ? (0xFF000000u | LoadingColorAt(col, row)) : chipPx;
        }
    }

    // Favourites star marker, left edge -- drawn before the opacity pass
    // below so it fades with the rest of the chip on hover/normal opacity,
    // same reasoning as the Claude status indicator's placement.
    if (showFavouriteMarker) DrawFavouriteMarker(pixels, width, height, item, color);
    if (entry.showProfileIcon) {
        BlendProfileIcon(entry.profile, pixels, width, height, (int)item.left + leftTextPad,
                               (int)item.top + (rowHeight - kProfileIconSize) / 2, item);
        leftTextPad += kProfileIconSize + kProfileIconGap;
    }

    COLORREF tx = labelTextColorAuto ? ContrastTextColor(color) : labelTextColor;
    BlendTextIntoPixels(screenDC, pixels, width, height, item.left + leftTextPad, item.top,
                        itemWidth - leftTextPad - paddingX, rowHeight, ItemDisplayText(entry), font,
                        chipColor, tx, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Claude Code status indicator, top-right corner -- drawn before the
    // opacity pass below so it fades with the rest of the chip on
    // hover/normal opacity instead of always looking fully solid.
    const int dotMargin = 4;
    // The chip's background color is user-configurable (see config.ini's
    // `colors`), so a fixed red/green/amber fill can end up low-contrast
    // against it -- a 1px border, auto-picked black or white by the same
    // luminance check already used for the label text (ContrastTextColor),
    // keeps every indicator legible regardless of that item's own color.
    // The border is solid even where the fill itself pulses (Attention),
    // so it stays a stable anchor rather than fading with it.
    UINT32 borderPx = [&] {
        COLORREF bc = claudeBorderColorAuto ? ContrastTextColor(color) : claudeBorderColor;
        return (UINT32(255) << 24) | (UINT32(GetRValue(bc)) << 16) | (UINT32(GetGValue(bc)) << 8) | UINT32(GetBValue(bc));
    }();
    auto drawBorderedSquare = [&](int left, int top, int size, UINT32 fillPx) {
        int right = left + size, bottom = top + size;
        int bRowStart = std::max(top, rowStart), bRowEnd = std::min(bottom, rowEnd);
        int bColStart = std::max(left, colStart), bColEnd = std::min(right, colEnd);
        for (int row = bRowStart; row < bRowEnd; row++) {
            for (int col = bColStart; col < bColEnd; col++) pixels[row * width + col] = borderPx;
        }
        int iRowStart = std::max(top + 1, rowStart), iRowEnd = std::min(bottom - 1, rowEnd);
        int iColStart = std::max(left + 1, colStart), iColEnd = std::min(right - 1, colEnd);
        for (int row = iRowStart; row < iRowEnd; row++) {
            for (int col = iColStart; col < iColEnd; col++) pixels[row * width + col] = fillPx;
        }
    };
    if (entry.loading) {
        // Radial spinner: kDots evenly spaced around a small circle, faded
        // from solid (auto-contrast accent color) down to the chip's own
        // background color going backwards from the current position --
        // reads as "still resolving this window's repo/branch/alias" (see
        // IsWindowLoading) without touching the chip's real color at all,
        // and takes priority over the AI status indicator since
        // ComputeAiStatus's folder match isn't reliable yet during this
        // window.
        const int kDots = 8, kSpinnerRadius = 6, kDotRadius = 2;
        int cx = (int)item.right - dotMargin - kSpinnerRadius - kDotRadius;
        int cy = (int)(item.top + item.bottom) / 2; // vertically centered on the item, unlike the
                                                      // top-anchored Claude status dot/ring below
        COLORREF accent = claudeBorderColorAuto ? ContrastTextColor(color) : claudeBorderColor;
        int activeIndex = (int)((GetTickCount64() / kClaudePulseIntervalMs) % kDots);
        for (int i = 0; i < kDots; i++) {
            double angle = -kPi / 2 + i * 2.0 * kPi / kDots;
            int dx = cx + (int)std::lround(kSpinnerRadius * cos(angle));
            int dy = cy + (int)std::lround(kSpinnerRadius * sin(angle));
            int distBack = (activeIndex - i + kDots) % kDots; // 0 at the lit dot, fading with distance
            double t = 1.0 - (double)distBack / kDots;
            UINT32 localBg = LoadingColorAt(dx, dy);
            BYTE bgR = (BYTE)((localBg >> 16) & 0xFF), bgG = (BYTE)((localBg >> 8) & 0xFF), bgB = (BYTE)(localBg & 0xFF);
            BYTE dr = (BYTE)(bgR + (GetRValue(accent) - (int)bgR) * t);
            BYTE dg = (BYTE)(bgG + (GetGValue(accent) - (int)bgG) * t);
            BYTE db = (BYTE)(bgB + (GetBValue(accent) - (int)bgB) * t);
            UINT32 dotPx = (UINT32(255) << 24) | (UINT32(dr) << 16) | (UINT32(dg) << 8) | UINT32(db);
            int dRowStart = std::max(dy - kDotRadius, rowStart), dRowEnd = std::min(dy + kDotRadius + 1, rowEnd);
            int dColStart = std::max(dx - kDotRadius, colStart), dColEnd = std::min(dx + kDotRadius + 1, colEnd);
            for (int row = dRowStart; row < dRowEnd; row++) {
                for (int col = dColStart; col < dColEnd; col++) {
                    if ((row - dy) * (row - dy) + (col - dx) * (col - dx) <= kDotRadius * kDotRadius) {
                        pixels[row * width + col] = dotPx;
                    }
                }
            }
        }
    } else if (entry.claudeStatus == ClaudeStatus::Working) {
        // Ring spinner: 8 cells in a 3x3 grid with an empty center, only
        // one lit at a time, advancing one step per pulse timer tick --
        // reads as a single square chasing itself around the ring. (A
        // brightness pulse on a single dot was tried first and judged too
        // subtle to notice at a glance.)
        COLORREF dotColor = claudeColorWorking;
        UINT32 dotPx = (UINT32(255) << 24) | (UINT32(GetRValue(dotColor)) << 16) |
                      (UINT32(GetGValue(dotColor)) << 8) | UINT32(GetBValue(dotColor));
        int activeIndex = (int)((GetTickCount64() / kClaudePulseIntervalMs) % 8);
        int baseX = (int)item.right - dotMargin - kRingSpan;
        int baseY = (int)item.top + dotMargin;
        int sqLeft = baseX + kRingCells[activeIndex][0] * kRingStride;
        int sqTop = baseY + kRingCells[activeIndex][1] * kRingStride;
        drawBorderedSquare(sqLeft, sqTop, kRingCellSize, dotPx);
    } else if (entry.claudeStatus == ClaudeStatus::Attention || entry.claudeStatus == ClaudeStatus::Waiting) {
        // A single big square, vertically centered on the item (unlike the
        // ring spinner above, which stays corner-anchored) -- red and
        // pulsing for Attention (blocked on a permission/MCP prompt, needs
        // the user right now), green and static for Waiting (a finished
        // turn, idle, nothing needed). Same footprint as the ring
        // spinner's 14x14 bounding box, so all three states occupy the
        // same visual "slot" regardless of which is showing.
        const int bigSize = 14;
        COLORREF dotColor = entry.claudeStatus == ClaudeStatus::Attention ? claudeColorAttention : claudeColorWaiting;
        int dr = GetRValue(dotColor), dg = GetGValue(dotColor), db = GetBValue(dotColor);
        if (entry.claudeStatus == ClaudeStatus::Attention) {
            // Pulse by blending toward the chip's own background color and
            // back -- the opacity pass below discards and recomputes this
            // pixel's alpha uniformly for the whole item, so only the RGB
            // value itself can carry a per-pixel animation through that
            // pass (see the ring spinner's construction for the same
            // reasoning). A faster cycle and a lower dim floor than a
            // typical pulse, since this state is meant to read as more
            // urgent than a calm animation.
            double phase = (GetTickCount64() % 900) / 900.0 * 2.0 * 3.14159265358979323846;
            double t = 0.25 + 0.75 * (0.5 + 0.5 * sin(phase));
            dr = (int)(r + (dr - (int)r) * t);
            dg = (int)(g + (dg - (int)g) * t);
            db = (int)(b + (db - (int)b) * t);
        }
        UINT32 dotPx = (UINT32(255) << 24) | (UINT32(dr) << 16) | (UINT32(dg) << 8) | UINT32(db);
        int sqTop = (int)item.top + (rowHeight - bigSize) / 2;
        int sqLeft = (int)item.right - dotMargin - bigSize;
        drawBorderedSquare(sqLeft, sqTop, bigSize, dotPx);
    }

    BYTE alpha = (BYTE)opacity;
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = colStart; col < colEnd; col++) {
            UINT32 px = pixels[row * width + col];
            BYTE pxR = (BYTE)((px >> 16) & 0xFF);
            BYTE pxG = (BYTE)((px >> 8) & 0xFF);
            BYTE pxB = (BYTE)(px & 0xFF);
            pixels[row * width + col] = (UINT32(alpha) << 24) | (UINT32((pxR * alpha) / 255) << 16) |
                                        (UINT32((pxG * alpha) / 255) << 8) | UINT32((pxB * alpha) / 255);
        }
    }
}

// Draws one fixed action button: same chip fill / highlight-brighten /
// opacity treatment as DrawHudItem, but a centered `glyph` instead of a
// left-aligned label, and no AI status indicator.
static void DrawActionButton(HDC screenDC, UINT32* pixels, int width, int height, const RECT& item,
                             const wchar_t* glyph, COLORREF color, bool highlighted, int opacity, HFONT font,
                             bool labelTextColorAuto, COLORREF labelTextColor) {
    BYTE r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
    if (highlighted) {
        r = (BYTE)std::min(255, (int)r + 32);
        g = (BYTE)std::min(255, (int)g + 32);
        b = (BYTE)std::min(255, (int)b + 32);
    }
    COLORREF chipColor = RGB(r, g, b);
    UINT32 chipPx = (UINT32(255) << 24) | (UINT32(r) << 16) | (UINT32(g) << 8) | UINT32(b);

    int rowStart = std::max((int)item.top, 0), rowEnd = std::min((int)item.bottom, height);
    int colStart = std::max((int)item.left, 0), colEnd = std::min((int)item.right, width);
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = colStart; col < colEnd; col++) pixels[row * width + col] = chipPx;
    }

    COLORREF tx = labelTextColorAuto ? ContrastTextColor(color) : labelTextColor;
    BlendTextIntoPixels(screenDC, pixels, width, height, item.left, item.top, item.right - item.left,
                        item.bottom - item.top, glyph, font, chipColor, tx,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    BYTE alpha = (BYTE)opacity;
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = colStart; col < colEnd; col++) {
            UINT32 px = pixels[row * width + col];
            BYTE pxR = (BYTE)((px >> 16) & 0xFF);
            BYTE pxG = (BYTE)((px >> 8) & 0xFF);
            BYTE pxB = (BYTE)(px & 0xFF);
            pixels[row * width + col] = (UINT32(alpha) << 24) | (UINT32((pxR * alpha) / 255) << 16) |
                                        (UINT32((pxG * alpha) / 255) << 8) | UINT32((pxB * alpha) / 255);
        }
    }
}

static UINT32 OpaquePixel(COLORREF c) {
    return 0xFF000000u | (UINT32(GetRValue(c)) << 16) | (UINT32(GetGValue(c)) << 8) | UINT32(GetBValue(c));
}

static COLORREF UsageRingColor(double percent, bool stale) {
    if (stale) return kUsageStaleColor;
    if (percent >= kUsageCriticalPercent) return kUsageCriticalColor;
    if (percent >= kUsageWarnPercent) return kUsageWarnColor;
    return kUsageOkColor;
}

// Draws one profile's usage ring group (see ProjectListHudUsageRing) at
// `item`: the chip in the profile's own color, its icon, the twin
// rings -- antialiased by supersampling -- then the same opacity pass as
// DrawHudItem.
static void DrawUsageRings(UINT32* pixels, int width, int height, int rowHeight, const RECT& item,
                           const ProjectListHudUsageRing& ring, int opacity) {
    int rowStart = std::max((int)item.top, 0), rowEnd = std::min((int)item.bottom, height);
    int colStart = std::max((int)item.left, 0), colEnd = std::min((int)item.right, width);
    // Without a chip color the group is left as the surface's own near-
    // transparent background, and only what's drawn on it shows.
    if (ring.hasChipColor) {
        UINT32 chipPx = OpaquePixel(ring.chipColor);
        for (int row = rowStart; row < rowEnd; row++) {
            for (int col = colStart; col < colEnd; col++) pixels[row * width + col] = chipPx;
        }
    }

    int left = (int)item.left + kUsageRingPad;
    if (ring.showProfileIcon) {
        BlendProfileIcon(ring.profile, pixels, width, height, left,
                         (int)item.top + (rowHeight - kProfileIconSize) / 2, item);
        left += kProfileIconSize + kUsageRingBadgeGap;
    }

    const double kPi = 3.14159265358979323846;
    double size = rowHeight, cx = left + size / 2, cy = item.top + size / 2;
    double stroke = size * 0.13;
    double outerMid = size / 2 - 1 - stroke / 2, innerMid = outerMid - stroke - 1.2;
    struct Band {
        double inner, outer, fraction;
        COLORREF fill;
    } bands[2] = {
        {outerMid - stroke / 2, outerMid + stroke / 2, ring.weeklyPercent / 100,
         UsageRingColor(ring.weeklyPercent, ring.stale)},
        {innerMid - stroke / 2, innerMid + stroke / 2, ring.sessionPercent / 100,
         UsageRingColor(ring.sessionPercent, ring.stale)},
    };
    // Unavailable: no numbers that could pass for a reading -- just the outer
    // ring's track, and an amber "!" inside it fading out and back in.
    int bandCount = 2;
    double glyphStrength = 0;
    if (ring.unavailable) {
        bands[0].fraction = 0;
        bandCount = 1;
        double phase = (GetTickCount64() % kUsageUnavailablePulseMs) / (double)kUsageUnavailablePulseMs * 2 * kPi;
        glyphStrength = 0.3 + 0.7 * (0.5 + 0.5 * cos(phase));
    }
    // The "!": a bar above a dot, sized to the ring.
    double barHalfWidth = size * 0.06, barTop = cy - size * 0.24, barBottom = cy + size * 0.05;
    double dotY = cy + size * 0.17, dotRadius = size * 0.065;
    const int kSamples = 4;
    int ringRight = std::min(colEnd, left + (int)size);
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = std::max(colStart, left); col < ringRight; col++) {
            // Premultiplied sums: a sample on the bare background adds the
            // chip's color when there is one, and nothing (no coverage)
            // when it's transparent.
            double sumR = 0, sumG = 0, sumB = 0, covered = 0;
            for (int sy = 0; sy < kSamples; sy++) {
                for (int sx = 0; sx < kSamples; sx++) {
                    double dx = col + (sx + 0.5) / kSamples - cx, dy = row + (sy + 0.5) / kSamples - cy;
                    double dist = sqrt(dx * dx + dy * dy);
                    double turn = atan2(dx, -dy) / (2 * kPi); // clockwise from 12 o'clock
                    if (turn < 0) turn += 1;
                    bool onBand = false;
                    COLORREF c = ring.chipColor;
                    for (int k = 0; k < bandCount; k++) {
                        const Band& b = bands[k];
                        if (dist >= b.inner && dist < b.outer) {
                            c = turn < b.fraction ? b.fill : kUsageTrackColor;
                            onBand = true;
                        }
                    }
                    double ddy = dy + cy - dotY;
                    bool onGlyph = ring.unavailable &&
                                   ((fabs(dx) <= barHalfWidth && dy + cy >= barTop && dy + cy <= barBottom) ||
                                    dx * dx + ddy * ddy <= dotRadius * dotRadius);
                    if (onGlyph) {
                        // Fading: amber over whatever is behind it -- the chip,
                        // or nothing on a transparent one.
                        double t = glyphStrength;
                        sumR += GetRValue(kUsageWarnColor) * t;
                        sumG += GetGValue(kUsageWarnColor) * t;
                        sumB += GetBValue(kUsageWarnColor) * t;
                        if (ring.hasChipColor) {
                            sumR += GetRValue(ring.chipColor) * (1 - t);
                            sumG += GetGValue(ring.chipColor) * (1 - t);
                            sumB += GetBValue(ring.chipColor) * (1 - t);
                        }
                        covered += ring.hasChipColor ? 1 : t;
                        continue;
                    }
                    if (!onBand && !ring.hasChipColor) continue;
                    sumR += GetRValue(c);
                    sumG += GetGValue(c);
                    sumB += GetBValue(c);
                    covered++;
                }
            }
            if (covered <= 0) continue;
            const int n = kSamples * kSamples;
            pixels[row * width + col] = (UINT32(std::min(255.0, covered * 255 / n)) << 24) | (UINT32(sumR / n) << 16) |
                                        (UINT32(sumG / n) << 8) | UINT32(sumB / n);
        }
    }

    // Scales the premultiplied pixels, keeping at least the background's
    // alpha of 1 so the whole group still takes the mouse.
    for (int row = rowStart; row < rowEnd; row++) {
        for (int col = colStart; col < colEnd; col++) {
            UINT32 px = pixels[row * width + col];
            UINT32 a = std::max<UINT32>(1, ((px >> 24) * opacity) / 255);
            pixels[row * width + col] = (a << 24) | (((((px >> 16) & 0xFF) * opacity) / 255) << 16) |
                                        (((((px >> 8) & 0xFF) * opacity) / 255) << 8) | (((px & 0xFF) * opacity) / 255);
        }
    }
}

static void RenderProjectListHud(HWND hud, ProjectListHudState* state) {
    if (!state || state->width <= 0 || state->height <= 0) return;
    if (state->entries.empty() && !state->showNewWindowButton) return; // nothing to draw at all

    int width = state->width;
    int height = state->height;
    int rowHeight = state->rowHeight;

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, bmp);

    UINT32* pixels = (UINT32*)bits;
    for (int i = 0; i < width * height; i++) pixels[i] = 0x01000000u;

    HFONT font = CreateHudFont(state->fontSize, FW_SEMIBOLD);

    // While reorder-dragging, the dragged item's own slot is left empty --
    // PaintDragGhost/MoveDragGhost draw it separately, in its own
    // always-on-top window, so it can float freely outside the HUD's own
    // bounds (see there).
    bool dragging = state->dragMode == ProjectListHudState::DragReorder;
    for (size_t i = 0; i < state->entries.size() && i < state->itemRects.size(); i++) {
        if (dragging && (int)i == state->reorderIndex) continue;
        bool highlighted = (int)i == state->hoverIndex;
        int opacity = highlighted ? state->hoverOpacity : state->normalOpacity;
        DrawHudItem(screenDC, pixels, width, height, rowHeight, state->entries[i], state->itemRects[i],
                    highlighted, opacity, EntryIsFavourite(state->entries[i]), state->labelTextColorAuto,
                    state->labelTextColor, font, state->claudeColorWorking, state->claudeColorAttention,
                    state->claudeColorWaiting, state->claudeBorderColorAuto, state->claudeBorderColor);
    }

    // "+" takes the color the next new window will get (see
    // ProjectListHudStyle::newWindowButtonColor); the other two are a
    // neutral grey, with close-all turning the usual caption-button red on
    // hover.
    static const wchar_t* const kGlyphs[3] = {L"+", L"–", L"×"};
    const COLORREF kNeutral = RGB(96, 96, 96), kCloseHover = RGB(196, 43, 28);
    for (int k = 0; k < ActionButtonCount(state); k++) {
        bool highlighted = state->hoverIndex == (int)state->entries.size() + k;
        int opacity = highlighted ? state->hoverOpacity : state->normalOpacity;
        COLORREF color = k == HudActionNewWindow ? state->newWindowButtonColor : kNeutral;
        if (k == HudActionCloseAll && highlighted) {
            color = kCloseHover;
            highlighted = false; // already the hover color -- don't brighten it further
        }
        DrawActionButton(screenDC, pixels, width, height, state->actionButtonRects[k], kGlyphs[k], color,
                         highlighted, opacity, font, state->labelTextColorAuto, state->labelTextColor);
    }

    DeleteObject(font);

    POINT ptSrc = {0, 0};
    SIZE sz = {width, height};
    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hud, screenDC, nullptr, &sz, memDC, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

// Repositions state->dragGhost to track the cursor -- cheap (a single
// SetWindowPos, no repainting), since the dragged item's *appearance*
// never changes for the duration of a drag, only its screen position. Call
// on every mouse-move frame of a DragReorder; see PaintDragGhost for the
// one-time paint that must happen first.
static void MoveDragGhost(ProjectListHudState* state) {
    if (!state || !state->dragGhost) return;
    int screenX = state->x + state->reorderCursorClient.x - state->reorderGrabOffset.x;
    int screenY = state->y + state->reorderCursorClient.y - state->reorderGrabOffset.y;
    // See PaintDragGhost's comment: toggling through HWND_NOTOPMOST forces a
    // real re-insertion at the front of the topmost band, which a plain
    // repeated HWND_TOPMOST call does not reliably do once some other
    // window (e.g. the shell's taskbar-hover helper) has gone topmost more
    // recently than we have.
    SetWindowPos(state->dragGhost, HWND_NOTOPMOST, screenX, screenY, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE);
    SetWindowPos(state->dragGhost, HWND_TOPMOST, screenX, screenY, 0, 0,
                SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSIZE);
}

// Paints state->dragGhost's appearance (the dragged item's chip) and
// positions it for the first time, at the start of a DragReorder -- a
// screen-coordinate window, entirely independent of the HUD's own bounds,
// so the item being dragged can move freely outside the HUD (unlike the
// grid of other items, which is confined to it). See MoveDragGhost for the
// cheap per-frame repositioning that follows: repainting on every
// mouse-move -- a full 32bpp bitmap create+draw+composite pass, on top of
// the main grid's own such pass -- measurably lagged behind fast cursor
// movement, which looked like the dragged item getting stuck/not keeping
// up. Since the content never changes mid-drag, painting it once is enough.
static void PaintDragGhost(ProjectListHudState* state) {
    if (!state || !state->dragGhost) return;
    if (state->reorderIndex < 0 || state->reorderIndex >= (int)state->entries.size() ||
        state->reorderIndex >= (int)state->itemRects.size()) {
        return;
    }
    const RECT& slot = state->itemRects[state->reorderIndex];
    int itemW = slot.right - slot.left, itemH = slot.bottom - slot.top;
    if (itemW <= 0 || itemH <= 0) return;

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = itemW;
    bmi.bmiHeader.biHeight = -itemH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return;
    }
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, bmp);

    UINT32* pixels = (UINT32*)bits;
    for (int i = 0; i < itemW * itemH; i++) pixels[i] = 0x01000000u;

    HFONT font = CreateHudFont(state->fontSize, FW_SEMIBOLD);
    RECT localRect = {0, 0, itemW, itemH}; // ghost's own bitmap -- always local-origin, unlike the
                                            // screen-position SetWindowPos call below
    // Drawn "highlighted" (brightened, like a hovered item) so the item
    // you're actively moving reads as visually active.
    DrawHudItem(screenDC, pixels, itemW, itemH, state->rowHeight, state->entries[state->reorderIndex],
                localRect, true, state->hoverOpacity, EntryIsFavourite(state->entries[state->reorderIndex]),
                state->labelTextColorAuto, state->labelTextColor, font, state->claudeColorWorking,
                state->claudeColorAttention, state->claudeColorWaiting, state->claudeBorderColorAuto,
                state->claudeBorderColor);
    DeleteObject(font);

    int screenX = state->x + state->reorderCursorClient.x - state->reorderGrabOffset.x;
    int screenY = state->y + state->reorderCursorClient.y - state->reorderGrabOffset.y;
    // Re-asserting HWND_TOPMOST on a window that's already topmost doesn't
    // reliably move it ahead of other topmost windows that appeared more
    // recently (e.g. the shell's taskbar-hover helper window) -- toggling
    // through HWND_NOTOPMOST first forces a real re-insertion at the front.
    // See MoveDragGhost for the same pattern, applied every frame.
    SetWindowPos(state->dragGhost, HWND_NOTOPMOST, screenX, screenY, itemW, itemH, SWP_NOACTIVATE);
    SetWindowPos(state->dragGhost, HWND_TOPMOST, screenX, screenY, itemW, itemH, SWP_NOACTIVATE | SWP_SHOWWINDOW);

    POINT ptSrc = {0, 0};
    SIZE sz = {itemW, itemH};
    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(state->dragGhost, screenDC, nullptr, &sz, memDC, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
}

// Shows the usage rings' strip exactly while the HUD is, at the right end of
// the band level with it, freshly painted; hides it otherwise.
static void SyncUsageStrip(HWND hud, ProjectListHudState* state) {
    if (!state || !state->usageStrip) return;
    int width = UsageRingsRowWidth(state), height = state->rowHeight;
    if (!IsWindowVisible(hud) || width <= 0 || height <= 0) {
        if (IsWindowVisible(state->usageStrip)) ShowWindow(state->usageStrip, SW_HIDE);
        if (state->usageHoverRing >= 0) {
            state->usageHoverRing = -1;
            SyncUsageTooltip(hud, state);
        }
        return;
    }

    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp) {
        HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, bmp);
        UINT32* pixels = (UINT32*)bits;
        // Nearly transparent rather than fully, so the gaps between groups
        // still take the mouse, same as the HUD's own background.
        for (int i = 0; i < width * height; i++) pixels[i] = 0x01000000u;
        for (size_t j = 0; j < state->usageRings.size() && j < state->usageRingRects.size(); j++) {
            DrawUsageRings(pixels, width, height, height, state->usageRingRects[j], state->usageRings[j],
                           state->normalOpacity);
        }
        POINT ptDst = {(int)state->dockRect.right - width, state->y}, ptSrc = {0, 0};
        SIZE sz = {width, height};
        BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(state->usageStrip, screenDC, &ptDst, &sz, memDC, &ptSrc, 0, &blend, ULW_ALPHA);
        SelectObject(memDC, oldBmp);
        DeleteObject(bmp);
    }
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);

    if (!IsWindowVisible(state->usageStrip)) {
        SetWindowPos(state->usageStrip, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }
    SyncUsageTooltip(hud, state);
}

void HideProjectListHud(HWND hud) {
    if (!hud) return;
    ShowWindow(hud, SW_HIDE);
    SyncItemTooltip(hud, (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA));
    SyncUsageStrip(hud, (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA));
}

void SetProjectListHudDocked(HWND hud, bool docked, int rowHeight, bool matchTaskbar) {
    ProjectListHudState* state = hud ? (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA) : nullptr;
    if (!state) return;
    // With the taskbar-matching backdrop, one extra row on top for its
    // border line (see taskbar_backdrop.h) -- FitIntoDock keeps the HUD
    // below it, the way the taskbar's own icons sit below its border.
    int bandHeight = std::max(kProjectListMinRowHeight, rowHeight) + (matchTaskbar ? 1 : 0);
    if (docked == state->docked && (!docked || bandHeight == state->dockBandHeight)) {
        if (matchTaskbar != state->matchTaskbar) { // only reachable while the hub is off
            state->matchTaskbar = matchTaskbar;
            SyncBackdrop(hud, state);
        }
        return;
    }
    state->matchTaskbar = matchTaskbar;

    bool modeChanged = docked != state->docked;
    if (docked && modeChanged && !RegisterAppBar(hud)) {
        // Without the band there's nowhere to put the hub -- it stays
        // hidden (see UpdateProjectListHud), and the next sync tries again.
        if (!state->appBarFailureLogged) LogWarn(L"hud: couldn't register as an AppBar -- hub hidden until it can");
        state->appBarFailureLogged = true;
        return;
    }
    state->appBarFailureLogged = false;
    if (!docked) {
        UnregisterAppBar(hud);
        state->fullscreenAppOpen = false;
        state->docked = false;
        SyncBackdrop(hud, state);
    }
    state->docked = docked;
    state->dockBandHeight = bandHeight;
    if (docked) RefreshDockRect(hud, state);
    if (modeChanged) {
        Log(L"hud: band %ls", docked ? L"reserved" : L"released");
        LoadPlacementForCurrentKey(state);
    }
    RelayoutDocked(hud, state);
}

// Widest label (padded, clamped) across `entries`, using the same font
// RenderProjectListHud paints normal (non-hover) rows with -- so the HUD is
// sized to fit what it's about to draw.
static int MeasureRequiredWidth(const std::vector<ProjectListHudEntry>& entries, int fontSize) {
    HDC screenDC = GetDC(nullptr);
    HFONT font = CreateHudFont(fontSize, FW_SEMIBOLD);
    HFONT oldFont = (HFONT)SelectObject(screenDC, font);
    int width = 0;
    for (const ProjectListHudEntry& entry : entries) {
        SIZE textSz = {0, 0};
        // A favourite reserves extra room on the left for its star marker
        // (see kFavouriteMarkerLeftPad vs. the plain paddingX every other
        // item uses) -- added on top of the usual measure padding so a
        // favourite's label isn't truncated any more than a non-favourite's
        // would be at the same text width.
        int reserve = kProjectListMeasurePaddingX + (EntryIsFavourite(entry) ? (kFavouriteMarkerLeftPad - 12) : 0) +
                      LabelIconsTextShift(entry);
        std::wstring text = ItemDisplayText(entry);
        GetTextExtentPoint32W(screenDC, text.c_str(), (int)text.size(), &textSz);
        width = std::max(width, (int)textSz.cx + reserve);
    }
    SelectObject(screenDC, oldFont);
    DeleteObject(font);
    ReleaseDC(nullptr, screenDC);
    return ClampInt(width, kProjectListMinWidth, kProjectListAutoMaxWidth);
}

// Rearranges `entries` to match `order` (a list of aliasKeys in the user's
// last-dragged order): entries whose aliasKey appears in `order` come
// first, in that relative order; any not found (e.g. a project opened since
// the last drag, so it has no position yet) are appended afterward,
// oldest-tracked first (trackSeq) -- i.e. plain append order, not wherever
// Windows happened to put that window on screen.
static void ApplyManualOrder(std::vector<ProjectListHudEntry>& entries, const std::vector<std::wstring>& order) {
    std::stable_sort(entries.begin(), entries.end(),
                     [&order](const ProjectListHudEntry& a, const ProjectListHudEntry& b) {
        auto ia = std::find(order.begin(), order.end(), a.aliasKey);
        auto ib = std::find(order.begin(), order.end(), b.aliasKey);
        bool aFound = ia != order.end(), bFound = ib != order.end();
        if (aFound != bFound) return aFound;
        if (aFound) return (ia - ib) < 0;
        return a.trackSeq < b.trackSeq;
    });
}

void UpdateProjectListHud(HWND hud, const std::vector<ProjectListHudEntry>& entries,
                          const ProjectListHudStyle& style, bool allProjectsDiscovered) {
    // An empty list is a valid hub as long as the new-window button is on:
    // that button alone is what's left when every VS Code window is closed,
    // and it's how the user opens one again. Only a hub with nothing at all
    // in it is skipped.
    if (entries.empty() && !style.showNewWindowButton) return;

    ProjectListHudState* state = (ProjectListHudState*)GetWindowLongPtrW(hud, GWLP_USERDATA);
    if (!state) return;
    // Windows still pumps this app's timers/WinEvents while TrackPopupMenu's
    // modal loop is running (and similarly, nothing stops a regular sync
    // from firing while the alias edit box is up, or mid-drag) -- resyncing
    // right then would re-assert HWND_TOPMOST on the HUD via
    // PositionProjectListHud (which can visually push it back above the
    // still-open menu/edit box), or clobber state->entries out from under
    // an in-progress drag's own live reordering. Skip the sync entirely
    // until whichever is active finishes; nothing here needs to be
    // live-updated while the user's attention is on any of them anyway.
    if (state->contextMenuOpen || state->editControl || state->dragMode != ProjectListHudState::DragNone) {
        return;
    }
    // No reserved band (the AppBar couldn't be registered -- see
    // SetProjectListHudDocked): nowhere to put the hub.
    if (!state->docked) {
        ShowWindow(hud, SW_HIDE);
        SyncUsageStrip(hud, state);
        return;
    }

    // Pull loading entries (see ProjectListHudEntry::loading) out before
    // drag-order matching below: it keys off rawLabel, which can still be
    // changing moment to moment while loading, and would otherwise make the
    // whole list visibly reshuffle for no action the user actually took. Keep them in their own fixed,
    // trackSeq-ordered block at the very end instead -- each one moves to
    // its proper place exactly once, when it finishes loading, not before.
    std::vector<ProjectListHudEntry> loadingEntries;
    std::vector<ProjectListHudEntry> settled;
    for (const ProjectListHudEntry& e : entries) {
        if (e.loading) loadingEntries.push_back(e);
        else settled.push_back(e);
    }
    std::sort(loadingEntries.begin(), loadingEntries.end(),
             [](const ProjectListHudEntry& a, const ProjectListHudEntry& b) { return a.trackSeq < b.trackSeq; });

    ApplyManualOrder(settled, state->manualOrder);
    // Remember where the items ended up, so a restart rebuilds this same
    // hub: the order the user dragged them into plus wherever the projects
    // they never dragged were appended. Cheap on the syncs where nothing
    // moved (see SaveHubItemOrder), which is nearly all of them. A loading
    // entry is left out of the order on purpose (its key can still change),
    // so this is every open project only while none of them is loading and
    // the app has found every window that was already open
    // (`allProjectsDiscovered`) -- which is what the second argument tells
    // the store.
    std::vector<std::wstring> displayOrder;
    displayOrder.reserve(settled.size());
    for (const ProjectListHudEntry& e : settled) displayOrder.push_back(e.aliasKey);
    SaveHubItemOrder(displayOrder, loadingEntries.empty() && allProjectsDiscovered);
    state->manualOrder = SavedHubItemOrder();

    // Keep a favourite's stored label in sync with its live hub item
    // whenever that project is actually open -- otherwise the favourites
    // menu (ShowNewWindowButtonMenu) would keep showing whatever
    // label happened to be captured back when "Add to Favourites" was
    // clicked, even after the hub item's own label later changes (e.g. the
    // window title reparses differently once VS Code picks up this app's
    // window.title setting, or the user sets/changes an alias).
    for (const ProjectListHudEntry& e : settled) {
        if (!e.path.empty() && !e.loading) RefreshFavouriteLabel(e.path, e.label, e.aliasKey);
    }

    std::vector<ProjectListHudEntry> sorted = settled;
    sorted.insert(sorted.end(), loadingEntries.begin(), loadingEntries.end());

    int rowHeight = std::max(kProjectListMinRowHeight, style.rowHeight);
    state->rowHeight = rowHeight;
    state->entries = sorted;
    state->showNewWindowButton = style.showNewWindowButton;
    state->newWindowButtonColor = style.newWindowButtonColor;
    state->usageRings = style.usageRings;
    int buttonReserve = ActionButtonsReserve(state); // after entries/rowHeight/showNewWindowButton are set
    size_t n = sorted.size();

    // Every item shares one width, sized to fit the widest label when not
    // manually resized. When manually resized, reuse the remembered per-item
    // width (manualItemWidth) rather than whatever state->width happened to
    // be -- state->width is a function of both that and the current entry
    // count, so re-deriving it here is what keeps every item the same width
    // no matter how many windows are currently tracked. The action buttons,
    // when shown, get fixed square slots on top of that (see
    // RebuildItemRects).
    int itemWidth = !state->manualWidth ? MeasureRequiredWidth(sorted, style.fontSize)
                                         : std::max(1, state->manualItemWidth);
    // With no entries the new-window button (the only one shown then, see
    // ActionButtonCount) is the whole hub: just its square, without the gap
    // buttonReserve carries to separate it from the last item there is no
    // longer any of.
    state->width = n > 0 ? (int)n * itemWidth + (int)(n - 1) * kProjectListGap + buttonReserve
                         : std::max(0, buttonReserve - kProjectListGap);
    state->height = rowHeight;
    FitIntoDock(state);
    // After FitIntoDock, since the band can cap the width.
    RebuildItemRects(state);

    state->fontSize = style.fontSize;
    state->labelTextColorAuto = style.labelTextColorAuto;
    state->labelTextColor = style.labelTextColor;
    state->claudeColorWorking = style.claudeColorWorking;
    state->claudeColorAttention = style.claudeColorAttention;
    state->claudeColorWaiting = style.claudeColorWaiting;
    state->claudeBorderColorAuto = style.claudeBorderColorAuto;
    state->claudeBorderColor = style.claudeBorderColor;
    state->normalOpacity = ClampInt(style.normalOpacity, 0, 255);
    state->hoverOpacity = ClampInt(style.hoverOpacity, 0, 255);
    state->activateOnHover = style.activateOnHover;
    if (!state->activateOnHover) EndProjectListHoverFocus(state, true);
    // The action buttons' hover "indices" are the sentinels from
    // sorted.size() up (see ProjectListHitTest) -- past the last valid entry
    // index, not out of range, while they're shown.
    int maxHoverIndex = (int)sorted.size() - 1 + ActionButtonCount(state);
    if (state->hoverIndex > maxHoverIndex) state->hoverIndex = -1;

    // Both the Working ring spinner and the Attention pulse need a repaint
    // every kClaudePulseIntervalMs to actually animate, but only while
    // there's something to animate -- started/stopped here so an idle
    // desktop (or one where nothing's currently animating) never pays for
    // it, same on-demand pattern as tracking.cpp's foreground-poll timer.
    bool anyAnimating = std::any_of(sorted.begin(), sorted.end(), [](const ProjectListHudEntry& e) {
        return e.loading || e.claudeStatus == ClaudeStatus::Working || e.claudeStatus == ClaudeStatus::Attention;
    }) || std::any_of(state->usageRings.begin(), state->usageRings.end(),
                      [](const ProjectListHudUsageRing& r) { return r.unavailable; });
    if (anyAnimating && !state->pulseTimerActive) {
        SetTimer(hud, kClaudePulseTimerId, kClaudePulseIntervalMs, nullptr);
        state->pulseTimerActive = true;
    } else if (!anyAnimating && state->pulseTimerActive) {
        KillTimer(hud, kClaudePulseTimerId);
        state->pulseTimerActive = false;
    }

    if (state->usageHoverRing >= (int)state->usageRings.size()) state->usageHoverRing = -1;

    RenderProjectListHud(hud, state);
    PositionProjectListHud(hud, state); // also syncs the rings' strip
    SyncItemTooltip(hud, state); // labels, widths and the hovered item can all have changed
}
