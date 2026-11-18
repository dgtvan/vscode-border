#include "note_template_editor.h"

#include "focus_trace.h"
#include "logger.h"
#include "note_editing.h"
#include "note_template.h"

#include <windowsx.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

const wchar_t* kClassName = L"VSCodeBorderNoteTemplateEditorWndClass";

// Control ids. IDOK/IDCANCEL are what IsDialogMessageW turns Enter and
// Escape into (see NoteTemplateEditorHandlesMessage), so Save and Close
// answer to those as well as to their own buttons.
const int kIdList = 101, kIdName = 102, kIdBody = 103;
const int kIdNew = 104, kIdDelete = 105, kIdSave = 106, kIdClose = 107;

const int kPad = 10, kGap = 6;
const int kListWidth = 190, kLabelHeight = 18, kRowHeight = 24, kButtonWidth = 86, kButtonHeight = 26;
const int kDefaultWidth = 720, kDefaultHeight = 460, kMinWidth = 520, kMinHeight = 320;

struct EditorState {
    HWND window = nullptr;
    HWND list = nullptr, name = nullptr, body = nullptr;
    HFONT font = nullptr;
    std::vector<NoteTemplate> items; // working copy, in file order
    int selected = -1;               // index into items, or -1 for an unsaved new template
    bool dirty = false;              // the name/body boxes differ from items[selected]
};

EditorState g_editor;

std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring ControlText(HWND control) {
    int len = GetWindowTextLengthW(control);
    if (len <= 0) return std::wstring();
    std::vector<wchar_t> buf((size_t)len + 1, L'\0');
    int got = GetWindowTextW(control, buf.data(), len + 1);
    return std::wstring(buf.data(), got > 0 ? (size_t)got : 0);
}

// The body boxes hold CRLF; note_templates.ini holds LF (see text_util.h),
// so they convert at the control boundary the same way the note popover's
// box does.
std::wstring ToLf(const std::wstring& text) {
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

std::wstring ToCrLf(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size() + text.size() / 8);
    for (wchar_t c : text) {
        if (c == L'\n') out += L"\r\n";
        else if (c != L'\r') out += c;
    }
    return out;
}

void SetDirty(bool dirty) {
    g_editor.dirty = dirty;
    EnableWindow(GetDlgItem(g_editor.window, kIdSave), dirty ? TRUE : FALSE);
}

// Shows items[selected] (or empty boxes for a new template) without the
// EN_CHANGE notifications that follow counting as the user's edits.
void ShowSelected() {
    bool isNew = g_editor.selected < 0 || g_editor.selected >= (int)g_editor.items.size();
    std::wstring name = isNew ? L"" : g_editor.items[g_editor.selected].name;
    std::wstring body = isNew ? L"" : ToCrLf(g_editor.items[g_editor.selected].body);
    SetWindowTextW(g_editor.name, name.c_str());
    SetWindowTextW(g_editor.body, body.c_str());
    SetDirty(false);
    EnableWindow(GetDlgItem(g_editor.window, kIdDelete), isNew ? FALSE : TRUE);
}

// Reloads the list from `items` and selects `select` (-1 for none).
void RefillList(int select) {
    SendMessageW(g_editor.list, LB_RESETCONTENT, 0, 0);
    for (const NoteTemplate& t : g_editor.items) {
        SendMessageW(g_editor.list, LB_ADDSTRING, 0, (LPARAM)t.name.c_str());
    }
    g_editor.selected = select;
    SendMessageW(g_editor.list, LB_SETCURSEL, (WPARAM)(select < 0 ? -1 : select), 0);
    ShowSelected();
}

// Writes the boxes into `items` and to disk. False means nothing was saved
// and the user has been told why, so the caller must not move on.
bool SaveCurrent() {
    std::wstring name = Trim(ControlText(g_editor.name));
    std::wstring body = ToLf(ControlText(g_editor.body));
    if (name.empty()) {
        MessageBoxW(g_editor.window, L"Give the template a name before saving it.", L"Note Templates",
                    MB_OK | MB_ICONINFORMATION);
        SetFocus(g_editor.name);
        return false;
    }
    if (Trim(body).empty()) {
        MessageBoxW(g_editor.window, L"The template has no text, so there would be nothing to put into a note.",
                    L"Note Templates", MB_OK | MB_ICONINFORMATION);
        SetFocus(g_editor.body);
        return false;
    }

    // A name that already belongs to a different template would replace it
    // once saved (see SaveNoteTemplates), so say so rather than letting one
    // quietly disappear.
    int clash = -1;
    for (size_t i = 0; i < g_editor.items.size(); i++) {
        if ((int)i == g_editor.selected) continue;
        if (_wcsicmp(g_editor.items[i].name.c_str(), name.c_str()) == 0) clash = (int)i;
    }
    if (clash >= 0) {
        std::wstring prompt = L"A template called \"" + g_editor.items[clash].name +
                              L"\" already exists.\r\n\r\nOK replaces its text with this one. Cancel goes back so "
                              L"you can give this template a different name.";
        if (MessageBoxW(g_editor.window, prompt.c_str(), L"Note Templates",
                        MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
            SetFocus(g_editor.name);
            return false;
        }
        g_editor.items.erase(g_editor.items.begin() + clash);
        if (g_editor.selected > clash) g_editor.selected--;
    }

    NoteTemplate saved{name, body};
    if (g_editor.selected >= 0 && g_editor.selected < (int)g_editor.items.size()) {
        g_editor.items[g_editor.selected] = saved;
    } else {
        g_editor.items.push_back(saved); // a new template goes at the end
        g_editor.selected = (int)g_editor.items.size() - 1;
    }

    if (!SaveNoteTemplates(g_editor.items)) {
        MessageBoxW(g_editor.window,
                    L"The templates couldn't be written to note_templates.ini, so this change isn't saved.",
                    L"Note Templates", MB_OK | MB_ICONWARNING);
        return false;
    }

    // Re-read, so the list shows exactly what is now stored (SaveNoteTemplates
    // drops and merges entries by its own rules), and keep this template
    // selected by name.
    g_editor.items = LoadNoteTemplates();
    int select = -1;
    for (size_t i = 0; i < g_editor.items.size(); i++) {
        if (_wcsicmp(g_editor.items[i].name.c_str(), name.c_str()) == 0) select = (int)i;
    }
    RefillList(select);
    Log(L"note templates: saved [%ls], %zu stored", name.c_str(), g_editor.items.size());
    return true;
}

// Asked before anything that would drop unsaved edits. True to go ahead.
bool ConfirmLeavingEdits() {
    if (!g_editor.dirty) return true;
    int answer = MessageBoxW(g_editor.window,
                             L"This template has unsaved changes.\r\n\r\nYes saves them, No discards them, "
                             L"Cancel stays here.",
                             L"Note Templates", MB_YESNOCANCEL | MB_ICONWARNING);
    if (answer == IDYES) return SaveCurrent();
    if (answer == IDNO) {
        SetDirty(false);
        return true;
    }
    return false;
}

void DeleteSelected() {
    if (g_editor.selected < 0 || g_editor.selected >= (int)g_editor.items.size()) return;
    std::wstring name = g_editor.items[g_editor.selected].name;
    std::wstring prompt = L"Delete the template \"" + name + L"\"?\r\n\r\nNotes already written from it are not touched.";
    if (MessageBoxW(g_editor.window, prompt.c_str(), L"Note Templates",
                    MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
        return;
    }
    std::vector<NoteTemplate> without = g_editor.items;
    without.erase(without.begin() + g_editor.selected);
    if (!SaveNoteTemplates(without)) {
        MessageBoxW(g_editor.window, L"The templates couldn't be written to note_templates.ini, so nothing was deleted.",
                    L"Note Templates", MB_OK | MB_ICONWARNING);
        return;
    }
    g_editor.items = LoadNoteTemplates();
    int select = g_editor.items.empty() ? -1 : std::min(g_editor.selected, (int)g_editor.items.size() - 1);
    SetDirty(false);
    RefillList(select);
    Log(L"note templates: deleted [%ls], %zu left", name.c_str(), g_editor.items.size());
}

void Layout(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int width = (int)rc.right, height = (int)rc.bottom;
    int buttonTop = height - kPad - kButtonHeight;
    int contentBottom = buttonTop - kGap;

    // Left column: label, list, then New/Delete under it.
    int listTop = kPad + kLabelHeight;
    SetWindowPos(GetDlgItem(hwnd, 201), nullptr, kPad, kPad, kListWidth, kLabelHeight, SWP_NOZORDER);
    SetWindowPos(g_editor.list, nullptr, kPad, listTop, kListWidth, std::max(40, contentBottom - listTop),
                 SWP_NOZORDER);
    SetWindowPos(GetDlgItem(hwnd, kIdNew), nullptr, kPad, buttonTop, kButtonWidth, kButtonHeight, SWP_NOZORDER);
    SetWindowPos(GetDlgItem(hwnd, kIdDelete), nullptr, kPad + kButtonWidth + kGap, buttonTop, kButtonWidth,
                 kButtonHeight, SWP_NOZORDER);

    // Right column: name row, then the body filling what's left.
    int right = kPad + kListWidth + kPad;
    int rightWidth = std::max(80, width - right - kPad);
    SetWindowPos(GetDlgItem(hwnd, 202), nullptr, right, kPad, rightWidth, kLabelHeight, SWP_NOZORDER);
    SetWindowPos(g_editor.name, nullptr, right, kPad + kLabelHeight, rightWidth, kRowHeight, SWP_NOZORDER);
    int bodyLabelTop = kPad + kLabelHeight + kRowHeight + kGap;
    SetWindowPos(GetDlgItem(hwnd, 203), nullptr, right, bodyLabelTop, rightWidth, kLabelHeight, SWP_NOZORDER);
    int bodyTop = bodyLabelTop + kLabelHeight;
    SetWindowPos(g_editor.body, nullptr, right, bodyTop, rightWidth, std::max(40, contentBottom - bodyTop),
                 SWP_NOZORDER);
    SetWindowPos(GetDlgItem(hwnd, kIdClose), nullptr, width - kPad - kButtonWidth, buttonTop, kButtonWidth,
                 kButtonHeight, SWP_NOZORDER);
    SetWindowPos(GetDlgItem(hwnd, kIdSave), nullptr, width - kPad - 2 * kButtonWidth - kGap, buttonTop, kButtonWidth,
                 kButtonHeight, SWP_NOZORDER);
}

LRESULT CALLBACK EditorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if ((id == kIdName || id == kIdBody) && code == EN_CHANGE) {
                if (!g_editor.dirty) SetDirty(true);
                return 0;
            }
            if (id == kIdList && code == LBN_SELCHANGE) {
                int picked = (int)SendMessageW(g_editor.list, LB_GETCURSEL, 0, 0);
                if (picked == g_editor.selected) return 0;
                if (!ConfirmLeavingEdits()) {
                    // Put the highlight back where the unsaved edits belong.
                    SendMessageW(g_editor.list, LB_SETCURSEL, (WPARAM)g_editor.selected, 0);
                    return 0;
                }
                // SaveCurrent (via ConfirmLeavingEdits) may have reordered or
                // reloaded the list, so re-read what is highlighted now.
                int now = (int)SendMessageW(g_editor.list, LB_GETCURSEL, 0, 0);
                g_editor.selected = (now == picked) ? picked : now;
                SendMessageW(g_editor.list, LB_SETCURSEL, (WPARAM)g_editor.selected, 0);
                ShowSelected();
                return 0;
            }
            if (id == kIdNew) {
                if (!ConfirmLeavingEdits()) return 0;
                g_editor.selected = -1;
                SendMessageW(g_editor.list, LB_SETCURSEL, (WPARAM)-1, 0);
                ShowSelected();
                SetFocus(g_editor.name);
                return 0;
            }
            if (id == kIdDelete) {
                DeleteSelected();
                return 0;
            }
            if (id == kIdSave || id == IDOK) {
                SaveCurrent();
                return 0;
            }
            if (id == kIdClose || id == IDCANCEL) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            break;
        }
        case WM_SIZE:
            if (g_editor.window) Layout(hwnd);
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO* mmi = (MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.x = kMinWidth;
            mmi->ptMinTrackSize.y = kMinHeight;
            return 0;
        }
        case WM_CLOSE:
            if (!ConfirmLeavingEdits()) return 0;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_editor.font) DeleteObject(g_editor.font);
            g_editor = EditorState();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

HWND MakeLabel(HWND parent, int id, const wchar_t* text, HINSTANCE hInstance) {
    return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0, parent,
                           (HMENU)(UINT_PTR)id, hInstance, nullptr);
}

HWND MakeButton(HWND parent, int id, const wchar_t* text, HINSTANCE hInstance, bool defaultButton) {
    return CreateWindowExW(0, L"BUTTON", text,
                           WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                               (defaultButton ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                           0, 0, 0, 0, parent, (HMENU)(UINT_PTR)id, hInstance, nullptr);
}

// The body box gets the same editing behaviour as the note popover's own:
// clickable "[ ]" checkboxes, Enter continuing a list, Ctrl+L, Tab to
// indent (see note_editing.h). A template is where a standing checklist is
// written, so it would be odd to have to type the markers here and only be
// able to click them there.
//
// Tab needs claiming twice over: DLGC_WANTTAB stops IsDialogMessageW
// (see NoteTemplateEditorHandlesMessage) taking it for focus navigation
// before the control ever sees it, and the handler then swallows it.
// Ctrl+Tab still moves focus, as it does in the note popover.
// The original procedure lives in the box's own GWLP_USERDATA rather than
// in the editor state, which is cleared on WM_DESTROY while the child
// windows are still being torn down and still sending messages here.
LRESULT CALLBACK BodySubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC original = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!original) return DefWindowProcW(hwnd, msg, wParam, lParam);
    if (msg == WM_GETDLGCODE && (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
        return CallWindowProcW(original, hwnd, msg, wParam, lParam) | DLGC_WANTTAB;
    }
    NoteEditBox box = {hwnd, false, g_editor.font};
    NoteEditHandled handled = HandleNoteEditMessage(box, msg, wParam, lParam);
    // No autosave here, so `saveNow` has nothing to do: an edit raises
    // EN_CHANGE like any other and the Save button lights up.
    if (handled.handled) return handled.result;
    return CallWindowProcW(original, hwnd, msg, wParam, lParam);
}

} // namespace

void ShowNoteTemplateEditor(HINSTANCE hInstance, HWND owner) {
    if (g_editor.window) {
        RequestForeground(g_editor.window, FocusTargetKind::OwnUi, L"note-template-editor");
        return;
    }

    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = EditorWndProc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = kClassName;
        RegisterClassW(&wc);
        registered = true;
    }

    // Centred on the monitor the cursor is on, so it opens where the user
    // just clicked the tray rather than on whichever monitor is "first".
    POINT cursor;
    GetCursorPos(&cursor);
    int x = cursor.x - kDefaultWidth / 2, y = cursor.y - kDefaultHeight / 2;
    MONITORINFO mi = {sizeof(mi)};
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        x = (int)(mi.rcWork.left + mi.rcWork.right) / 2 - kDefaultWidth / 2;
        y = (int)(mi.rcWork.top + mi.rcWork.bottom) / 2 - kDefaultHeight / 2;
    }

    HWND hwnd = CreateWindowExW(0, kClassName, L"Note Templates",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, kDefaultWidth, kDefaultHeight, owner,
                                nullptr, hInstance, nullptr);
    if (!hwnd) {
        LogWarn(L"note templates: couldn't create the editor window, lastError=%lu", GetLastError());
        return;
    }
    g_editor.window = hwnd;

    MakeLabel(hwnd, 201, L"Templates", hInstance);
    g_editor.list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_HASSTRINGS, 0,
                                    0, 0, 0, hwnd, (HMENU)(UINT_PTR)kIdList, hInstance, nullptr);
    MakeLabel(hwnd, 202, L"Name", hInstance);
    g_editor.name = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0, hwnd,
                                    (HMENU)(UINT_PTR)kIdName, hInstance, nullptr);
    MakeLabel(hwnd, 203, L"Text put into the note", hInstance);
    g_editor.body = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", nullptr,
                                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL |
                                        ES_WANTRETURN | ES_NOHIDESEL,
                                    0, 0, 0, 0, hwnd, (HMENU)(UINT_PTR)kIdBody, hInstance, nullptr);
    MakeButton(hwnd, kIdNew, L"New", hInstance, false);
    MakeButton(hwnd, kIdDelete, L"Delete", hInstance, false);
    MakeButton(hwnd, kIdSave, L"Save", hInstance, true);
    MakeButton(hwnd, kIdClose, L"Close", hInstance, false);

    g_editor.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        SendMessageW(child, WM_SETFONT, (WPARAM)g_editor.font, TRUE);
    }
    SendMessageW(g_editor.body, EM_SETLIMITTEXT, 0, 0);
    NoteEditBox bodyBox = {g_editor.body, false, g_editor.font};
    ApplyNoteTabStops(bodyBox);
    WNDPROC bodyProc = (WNDPROC)SetWindowLongPtrW(g_editor.body, GWLP_WNDPROC, (LONG_PTR)BodySubclassProc);
    SetWindowLongPtrW(g_editor.body, GWLP_USERDATA, (LONG_PTR)bodyProc);

    g_editor.items = LoadNoteTemplates();
    RefillList(g_editor.items.empty() ? -1 : 0);
    Layout(hwnd);
    ShowWindow(hwnd, SW_SHOW);
    RequestForeground(hwnd, FocusTargetKind::OwnUi, L"note-template-editor");
    SetFocus(g_editor.items.empty() ? g_editor.name : g_editor.list);
    Log(L"note templates: editor opened, %zu stored", g_editor.items.size());
}

void CloseNoteTemplateEditor() {
    if (g_editor.window) DestroyWindow(g_editor.window);
}

bool NoteTemplateEditorHandlesMessage(MSG* msg) {
    if (!g_editor.window || !msg) return false;
    if (msg->hwnd != g_editor.window && !IsChild(g_editor.window, msg->hwnd)) return false;
    return IsDialogMessageW(g_editor.window, msg) != 0;
}
