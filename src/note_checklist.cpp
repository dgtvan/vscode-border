#include "note_checklist.h"

#include "logger.h"

#include <windowsx.h>

#include <algorithm>
#include <vector>

namespace {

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
LONG CharFromPoint(const NoteChecklistBox& box, POINT pt) {
    if (box.rich) {
        POINTL p = {pt.x, pt.y};
        return (LONG)SendMessageW(box.edit, EM_CHARFROMPOS, 0, (LPARAM)&p);
    }
    // A plain EDIT packs the index into the low word, so it can't answer
    // past 65535 characters -- the fallback box only, and only for a note
    // far longer than one anybody keeps against a project.
    return (LONG)LOWORD(SendMessageW(box.edit, EM_CHARFROMPOS, 0, MAKELPARAM(pt.x, pt.y)));
}

// Client coords of character `index`, used to bound the marker's own cell:
// EM_CHARFROMPOS answers with the *nearest* character, so without this a
// click out to the right of a short line, or below the last line, would read
// as a click on that line's marker.
POINT PosFromChar(const NoteChecklistBox& box, LONG index) {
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

FontMetrics MeasureFont(const NoteChecklistBox& box) {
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
LONG MarkerHitTest(const NoteChecklistBox& box, POINT pt, bool* checked) {
    LONG at = CharFromPoint(box, pt);
    if (at < 0) return -1;
    LRESULT line = SendMessageW(box.edit, EM_LINEFROMCHAR, (WPARAM)at, 0);
    if (line < 0) return -1;
    LRESULT lineStart = SendMessageW(box.edit, EM_LINEINDEX, (WPARAM)line, 0);
    if (lineStart < 0) return -1;
    NoteChecklistMarker marker = FindNoteChecklistMarker(LineText(box.edit, (int)line));
    if (!marker.found) return -1;
    LONG start = (LONG)lineStart + marker.indent;
    if (at < start || at >= start + kNoteChecklistMarkerWidth) return -1;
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
void ToggleCheckbox(const NoteChecklistBox& box, LONG markerStart, bool checked) {
    SendMessageW(box.edit, EM_SETSEL, (WPARAM)(markerStart + 1), (LPARAM)(markerStart + 2));
    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)(checked ? L" " : L"x"));
    LONG caret = markerStart + kNoteChecklistMarkerWidth;
    SendMessageW(box.edit, EM_SETSEL, (WPARAM)caret, (LPARAM)caret);
    Log(L"note checklist: %ls an item", checked ? L"unticked" : L"ticked");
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

// Enter on a checklist item starts the next one, indented to match, so a
// list is typed without retyping the marker. An item with nothing in it ends
// the list instead: the marker comes off that line and the Enter is
// swallowed, which is a way out of a list that needs no special key.
// Anything else returns false, and Enter does what it always did.
bool ContinueChecklist(const NoteChecklistBox& box) {
    CaretLine info = LineAtCaret(box.edit);
    if (!info.valid) return false;
    NoteChecklistMarker marker = FindNoteChecklistMarker(info.text);
    if (!marker.found) return false;
    size_t bodyAt = (size_t)marker.indent + kNoteChecklistMarkerWidth;
    // A caret inside the marker isn't "after the item", so Enter there
    // splits the line as it normally would rather than starting an item.
    if (info.caret < info.lineStart + (LONG)bodyAt) return false;
    if (info.text.substr(bodyAt).find_first_not_of(L" \t") == std::wstring::npos) {
        SendMessageW(box.edit, EM_SETSEL, (WPARAM)(info.lineStart + marker.indent),
                     (LPARAM)(info.lineStart + (LONG)info.text.size()));
        SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)L"");
        return true;
    }
    // Rich Edit takes a lone CR as the paragraph break; a plain EDIT needs
    // the pair.
    std::wstring next = box.rich ? L"\r" : L"\r\n";
    next += info.text.substr(0, (size_t)marker.indent);
    next += L"[ ] ";
    SendMessageW(box.edit, EM_REPLACESEL, TRUE, (LPARAM)next.c_str());
    return true;
}

// Ctrl+L makes the caret's line a checklist item, or takes the marker off a
// line that already is one -- a checkbox without typing the brackets, and
// the way back from a line that became one by mistake.
bool ToggleChecklistLine(const NoteChecklistBox& box) {
    CaretLine info = LineAtCaret(box.edit);
    if (!info.valid) return false;
    NoteChecklistMarker marker = FindNoteChecklistMarker(info.text);
    if (marker.found) {
        size_t cut = (size_t)marker.indent + kNoteChecklistMarkerWidth;
        if (cut < info.text.size() && info.text[cut] == L' ') ++cut; // the marker's own trailing space
        LONG start = info.lineStart + marker.indent;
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

} // namespace

NoteChecklistMarker FindNoteChecklistMarker(const std::wstring& line) {
    NoteChecklistMarker marker;
    size_t at = line.find_first_not_of(L" \t");
    if (at == std::wstring::npos || at + 2 >= line.size()) return marker;
    if (line[at] != L'[' || line[at + 2] != L']') return marker;
    wchar_t inner = line[at + 1];
    if (inner == L' ') marker.checked = false;
    else if (inner == L'x' || inner == L'X') marker.checked = true;
    else return marker;
    marker.found = true;
    marker.indent = (int)at;
    return marker;
}

NoteChecklistHandled HandleNoteChecklistMessage(const NoteChecklistBox& box, UINT msg, WPARAM wParam, LPARAM lParam) {
    NoteChecklistHandled done;
    if (!box.edit) return done;
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_RETURN && !ctrl && (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
                // Typing, so the popover's own idle autosave covers it.
                done.handled = ContinueChecklist(box);
            } else if (wParam == 'L' && ctrl) {
                done.saveNow = ToggleChecklistLine(box);
                done.handled = true; // swallowed either way, so the control can't take Ctrl+L for something else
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
