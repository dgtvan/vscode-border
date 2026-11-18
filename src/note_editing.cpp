#include "note_editing.h"

#include "logger.h"

#define _RICHEDIT_VER 0x0500
#include <richedit.h>

#include <windowsx.h>

#include <algorithm>
#include <vector>

namespace {

bool IsBlank(wchar_t c) {
    return c == L' ' || c == L'\t';
}

// Whether a marker starts exactly at `at`. The character before it has to be
// whitespace (or nothing), so the brackets inside a word -- "array[x] = 1"
// -- aren't read as a checkbox; what follows the marker is not restricted,
// so "[x]done" counts.
bool MarkerStartsAt(const std::wstring& line, size_t at, bool* checked) {
    if (at + 2 >= line.size()) return false;
    if (line[at] != L'[' || line[at + 2] != L']') return false;
    if (at > 0 && !IsBlank(line[at - 1])) return false;
    wchar_t inner = line[at + 1];
    if (inner == L' ') *checked = false;
    else if (inner == L'x' || inner == L'X') *checked = true;
    else return false;
    return true;
}

// The text of `line` without its break. Rich Edit and a plain EDIT answer
// EM_GETLINE the same way: the first word of the buffer holds its size in
// characters, and what comes back isn't null-terminated.
std::wstring LineText(HWND edit, int line) {
    LRESULT start = SendMessageW(edit, EM_LINEINDEX, (WPARAM)line, 0);
    if (start < 0) return std::wstring();
    LRESULT length = SendMessageW(edit, EM_LINELENGTH, (WPARAM)start, 0);
    if (length <= 0) return std::wstring();
    std::vector<wchar_t> buf((size_t)length + 2, L'\0');
    *(WORD*)buf.data() = (WORD)(length + 1);
    LRESULT got = SendMessageW(edit, EM_GETLINE, (WPARAM)line, (LPARAM)buf.data());
    if (got <= 0) return std::wstring();
    return std::wstring(buf.data(), (size_t)std::min<LRESULT>(got, length));
}

// Character index at `pt` (client coords). The two control types take
// opposite arguments for this one message.
LONG CharFromPoint(const NoteEditBox& box, POINT pt) {
    if (box.rich) {
        POINTL p = {pt.x, pt.y};
        return (LONG)SendMessageW(box.edit, EM_CHARFROMPOS, 0, (LPARAM)&p);
    }
    // A plain EDIT packs the index into the low word, so it can't answer
    // past 65535 characters -- the fallback box only, and only for a note
    // far longer than one anybody keeps against a project.
    return (LONG)LOWORD(SendMessageW(box.edit, EM_CHARFROMPOS, 0, MAKELPARAM(pt.x, pt.y)));
}

// Client coords of character `index`, used to bound a marker's own cell:
// EM_CHARFROMPOS answers with the *nearest* character, so without this a
// click out to the right of a short line, or below the last line, would read
// as a click on that line's marker.
POINT PosFromChar(const NoteEditBox& box, LONG index) {
    POINT pt = {0, 0};
    if (box.rich) {
        POINTL p = {0, 0};
        SendMessageW(box.edit, EM_POSFROMCHAR, (WPARAM)&p, (LPARAM)index);
        pt.x = p.x;
        pt.y = p.y;
        return pt;
    }
    LRESULT packed = SendMessageW(box.edit, EM_POSFROMCHAR, (WPARAM)index, 0);
    pt.x = (short)LOWORD(packed);
    pt.y = (short)HIWORD(packed);
    return pt;
}

// A line's height and an average character's width in the box's font, for
// bounding a marker's cell. Either comes back 0 if it can't be measured,
// which the hit test reads as "don't bound it that way".
struct FontMetrics {
    int lineHeight = 0;
    int charWidth = 0;
};

FontMetrics MeasureFont(const NoteEditBox& box) {
    FontMetrics metrics;
    HDC dc = GetDC(box.edit);
    if (!dc) return metrics;
    HFONT previous = box.font ? (HFONT)SelectObject(dc, box.font) : nullptr;
    TEXTMETRICW tm = {};
    if (GetTextMetricsW(dc, &tm)) {
        metrics.lineHeight = (int)(tm.tmHeight + tm.tmExternalLeading);
        metrics.charWidth = (int)tm.tmAveCharWidth;
    }
    if (previous) SelectObject(dc, previous);
    ReleaseDC(box.edit, dc);
    return metrics;
}

// The character index of the marker `pt` is on, or -1 if it isn't on one.
// `checked` (optional) comes back as that marker's current state.
LONG MarkerHitTest(const NoteEditBox& box, POINT pt, bool* checked) {
    LONG at = CharFromPoint(box, pt);
    if (at < 0) return -1;
    LRESULT line = SendMessageW(box.edit, EM_LINEFROMCHAR, (WPARAM)at, 0);
    if (line < 0) return -1;
    LRESULT lineStart = SendMessageW(box.edit, EM_LINEINDEX, (WPARAM)line, 0);
    if (lineStart < 0) return -1;
    NoteChecklistMarker marker = NoteChecklistMarkerAt(LineText(box.edit, (int)line), (int)(at - lineStart));
    if (!marker.found) return -1;
    LONG start = (LONG)lineStart + marker.offset;
    POINT left = PosFromChar(box, start);
    POINT after = PosFromChar(box, start + kNoteChecklistMarkerWidth);
    if (pt.x < left.x) return -1;
    FontMetrics metrics = MeasureFont(box);
    // The character after the marker only bounds it when it sits on the same
    // row: a marker that ends a wrapped line puts that character on the next
    // one, and a plain EDIT answers -1 for a position past the last
    // character at all. Either way the font's own width stands in, which is
    // what keeps a click out to the right of a short line from reading as a
    // click on its marker.
    LONG right = (after.y == left.y && after.x > left.x)
                     ? after.x
                     : (metrics.charWidth > 0 ? left.x + kNoteChecklistMarkerWidth * metrics.charWidth : 0);
    if (right > left.x && pt.x >= right) return -1;
    if (metrics.lineHeight > 0 && (pt.y < left.y || pt.y >= left.y + metrics.lineHeight)) return -1;
    if (checked) *checked = marker.checked;
    return start;
}

// Ticks or unticks the marker at `markerStart` by replacing just the
// character between the brackets, leaving the caret after it rather than
// selecting anything.
void ToggleCheckbox(const NoteEditBox& box, LONG markerStart, bool checked) {
    SendMessageW(box.edit, EM_SETSEL, (WPARAM)(markerStart + 1), (LPARAM)(markerStart + 2));
    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)(checked ? L" " : L"x"));
    LONG caret = markerStart + kNoteChecklistMarkerWidth;
    SendMessageW(box.edit, EM_SETSEL, (WPARAM)caret, (LPARAM)caret);
    Log(L"note editing: %ls a checklist item", checked ? L"unticked" : L"ticked");
}

// The line the caret is on, which is what the keyboard shortcuts work from.
struct CaretLine {
    bool valid = false;
    LONG caret = 0;     // character index of the caret (the selection's start)
    LONG lineStart = 0; // character index the line begins at
    std::wstring text;  // the line itself, without its break
};

CaretLine LineAtCaret(HWND edit) {
    CaretLine info;
    DWORD start = 0, end = 0;
    SendMessageW(edit, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
    info.caret = (LONG)start;
    LRESULT line = SendMessageW(edit, EM_LINEFROMCHAR, (WPARAM)info.caret, 0);
    if (line < 0) return info;
    LRESULT lineStart = SendMessageW(edit, EM_LINEINDEX, (WPARAM)line, 0);
    if (lineStart < 0) return info;
    info.lineStart = (LONG)lineStart;
    info.text = LineText(edit, (int)line);
    info.valid = true;
    return info;
}

// Enter after a checklist item that leads its line starts the next one,
// indented to match, so a list is typed without retyping the marker. An item
// with nothing in it ends the list instead: the marker comes off that line
// and the Enter is swallowed, which is a way out of a list that needs no
// special key. Anything else returns false, and Enter does what it always
// did -- including on a line whose only marker sits at the end, which is a
// checkbox to click rather than a list to continue.
bool ContinueChecklist(const NoteEditBox& box) {
    CaretLine info = LineAtCaret(box.edit);
    if (!info.valid) return false;
    NoteChecklistMarker marker = LeadingNoteChecklistMarker(info.text);
    if (!marker.found) return false;
    size_t bodyAt = (size_t)marker.offset + kNoteChecklistMarkerWidth;
    // A caret inside the marker isn't "after the item", so Enter there
    // splits the line as it normally would rather than starting an item.
    if (info.caret < info.lineStart + (LONG)bodyAt) return false;
    if (info.text.substr(bodyAt).find_first_not_of(L" \t") == std::wstring::npos) {
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)(info.lineStart + marker.offset),
                     (LPARAM)(info.lineStart + (LONG)info.text.size()));
        SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"");
        return true;
    }
    // Rich Edit takes a lone CR as the paragraph break; a plain EDIT needs
    // the pair.
    std::wstring next = box.rich ? L"\r" : L"\r\n";
    next += info.text.substr(0, (size_t)marker.offset);
    next += L"[ ] ";
    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)next.c_str());
    return true;
}

// Ctrl+L makes the caret's line a checklist item, or takes the marker off a
// line that already leads with one -- a checkbox without typing the
// brackets, and the way back from a line that became one by mistake. A
// marker further along the line is left alone: it belongs to that text, not
// to the line as a whole.
bool ToggleChecklistLine(const NoteEditBox& box) {
    CaretLine info = LineAtCaret(box.edit);
    if (!info.valid) return false;
    NoteChecklistMarker marker = LeadingNoteChecklistMarker(info.text);
    if (marker.found) {
        size_t cut = (size_t)marker.offset + kNoteChecklistMarkerWidth;
        if (cut < info.text.size() && info.text[cut] == L' ') ++cut; // the marker's own trailing space
        LONG start = info.lineStart + marker.offset;
        LONG end = info.lineStart + (LONG)cut;
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)start, (LPARAM)end);
        SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"");
        LONG caret = std::max(start, info.caret - (end - start));
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)caret, (LPARAM)caret);
    } else {
        size_t indent = info.text.find_first_not_of(L" \t");
        if (indent == std::wstring::npos) indent = info.text.size();
        LONG start = info.lineStart + (LONG)indent;
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)start, (LPARAM)start);
        SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"[ ] ");
        LONG caret = std::max(info.caret, start) + 4; // past the marker and its space
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)caret, (LPARAM)caret);
    }
    return true;
}

// Shift+Tab: one indent level off the front of the caret's line -- a tab if
// that is what indents it, otherwise up to kNoteIndentWidth spaces, so a
// note indented either way outdents by one press. Returns false when the
// line isn't indented, which leaves Shift+Tab doing nothing rather than
// eating into the text.
bool OutdentCaretLine(const NoteEditBox& box) {
    CaretLine info = LineAtCaret(box.edit);
    if (!info.valid || info.text.empty()) return false;
    size_t remove = 0;
    if (info.text[0] == L'\t') {
        remove = 1;
    } else {
        while (remove < (size_t)kNoteIndentWidth && remove < info.text.size() && info.text[remove] == L' ') ++remove;
    }
    if (remove == 0) return false;
    SendMessageW(box.edit, EM_SETSEL, (WPARAM)info.lineStart, (LPARAM)(info.lineStart + (LONG)remove));
    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"");
    return true;
}

} // namespace

NoteChecklistMarker NoteChecklistMarkerAt(const std::wstring& line, int column) {
    NoteChecklistMarker marker;
    if (column < 0) return marker;
    // A marker is three characters wide, so the click can have landed on any
    // of them: try the two offsets before `column` as well as `column`
    // itself, nearest first.
    for (int back = 0; back < kNoteChecklistMarkerWidth; back++) {
        int at = column - back;
        if (at < 0) break;
        bool checked = false;
        if (!MarkerStartsAt(line, (size_t)at, &checked)) continue;
        marker.found = true;
        marker.offset = at;
        marker.checked = checked;
        return marker;
    }
    return marker;
}

NoteChecklistMarker LeadingNoteChecklistMarker(const std::wstring& line) {
    NoteChecklistMarker marker;
    size_t at = line.find_first_not_of(L" \t");
    if (at == std::wstring::npos) return marker;
    bool checked = false;
    if (!MarkerStartsAt(line, at, &checked)) return marker;
    marker.found = true;
    marker.offset = (int)at;
    marker.checked = checked;
    return marker;
}

void ApplyNoteTabStops(const NoteEditBox& box) {
    if (!box.edit) return;
    if (!box.rich) {
        // A plain EDIT measures tab stops in dialog template units, four to
        // an average character, and defaults to one every 32 -- so half is
        // 16. One value sets every stop to a multiple of it.
        int stop = 16;
        SendMessageW(box.edit, EM_SETTABSTOPS, (WPARAM)1, (LPARAM)&stop);
        InvalidateRect(box.edit, nullptr, TRUE);
        return;
    }
    // Rich Edit holds tab stops per paragraph and only applies a paragraph
    // format to the selection, so the whole text is selected for the call
    // and the caret put back afterwards. The stops are listed out rather
    // than given once: past the last one it falls back to its own default
    // spacing, which is the width being replaced here.
    PARAFORMAT pf = {};
    pf.cbSize = sizeof(pf);
    pf.dwMask = PFM_TABSTOPS;
    pf.cTabCount = MAX_TAB_STOPS;
    for (int i = 0; i < MAX_TAB_STOPS; i++) pf.rgxTabs[i] = (i + 1) * kNoteTabWidthTwips;
    CHARRANGE selection = {0, 0};
    SendMessageW(box.edit, EM_EXGETSEL, 0, (LPARAM)&selection);
    SendMessageW(box.edit, EM_SETSEL, 0, (LPARAM)-1);
    SendMessageW(box.edit, EM_SETPARAFORMAT, 0, (LPARAM)&pf);
    SendMessageW(box.edit, EM_EXSETSEL, 0, (LPARAM)&selection);
}

NoteEditHandled HandleNoteEditMessage(const NoteEditBox& box, UINT msg, WPARAM wParam, LPARAM lParam) {
    NoteEditHandled done;
    if (!box.edit) return done;
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_RETURN && !ctrl && !shift) {
                // Typing, so the popover's own idle autosave covers it.
                done.handled = ContinueChecklist(box);
            } else if (wParam == 'L' && ctrl) {
                done.saveNow = ToggleChecklistLine(box);
                done.handled = true; // swallowed either way, so the control can't take Ctrl+L for something else
            } else if (wParam == VK_TAB && !ctrl) {
                // The popover is a plain window, so nothing moves focus on
                // Tab here and the key is free to indent. Ctrl+Tab is left
                // alone as the way out to the buttons for anyone who wants
                // it; Escape and the mouse are the others.
                if (shift) {
                    OutdentCaretLine(box);
                } else {
                    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"\t");
                }
                done.handled = true; // swallowed either way: a Tab must never leave the text box
            }
            return done;
        case WM_CHAR:
            // A Tab handled above still arrives here as a character once
            // TranslateMessage has had it, which would insert a second one.
            if (wParam == VK_TAB && !ctrl) {
                done.handled = true;
                return done;
            }
            return done;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            // Ctrl+click is the link gesture (the popover opens URLs on it),
            // so a Ctrl+click is left alone even over a marker.
            if (ctrl) return done;
            POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            bool checked = false;
            LONG markerStart = MarkerHitTest(box, pt, &checked);
            if (markerStart < 0) return done;
            // Swallowing the click keeps the control from focusing itself or
            // starting a selection drag from it, neither of which belongs on
            // a checkbox -- so focus is taken here instead. The second click
            // of a double-click deliberately does nothing: toggling twice
            // would just undo the first.
            SetFocus(box.edit);
            if (msg == WM_LBUTTONDOWN) {
                ToggleCheckbox(box, markerStart, checked);
                done.saveNow = true; // ticking something off is one deliberate act
            }
            done.handled = true;
            return done;
        }
        case WM_SETCURSOR: {
            // A hand over the marker, the same way a link announces itself --
            // otherwise nothing says the brackets can be clicked.
            if (LOWORD(lParam) != HTCLIENT) return done;
            POINT pt;
            if (!GetCursorPos(&pt) || !ScreenToClient(box.edit, &pt)) return done;
            if (MarkerHitTest(box, pt, nullptr) < 0) return done;
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            done.handled = true;
            done.result = TRUE; // anything but zero stops the control setting its own cursor
            return done;
        }
        default:
            return done;
    }
}
