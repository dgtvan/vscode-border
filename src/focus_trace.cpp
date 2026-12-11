#include "focus_trace.h"

#include "logger.h"

#include <deque>
#include <unordered_map>

// How close together this app's own activation requests have to be to
// count as one burst. Generous enough to span a mouse sweep across the
// whole project-list HUD (which fires one request per item crossed), short
// enough that two deliberate, separate clicks never merge into one.
static const DWORD kRequestBurstWindowMs = 1500;

// The same idea for *observed* foreground changes, which play out far more
// slowly: a batch of VS Code windows launching at once takes seconds to
// appear and fight over the foreground (measured on this machine: three
// windows across ~2.3s on a two-favourite startup), so a 1.5s window would
// see each one in isolation and never spot the pattern.
static const DWORD kForegroundChurnWindowMs = 5000;

// Distinct target windows within the relevant window before it is called a
// storm. Two is a normal pattern (activate an item, then restore the
// previous foreground on mouse-leave, see EndProjectListHoverFocus) --
// three different windows coming forward is not.
static const size_t kStormDistinctTargets = 3;

// A foreground change landing this soon after one of our own
// RequestForeground calls is almost certainly that call taking effect,
// rather than the user alt-tabbing at exactly that moment.
static const DWORD kAttributionWindowMs = 400;

// How long after something this app did that a burst of foreground changes
// is still plausibly its fault. Rapid switching between VS Code windows is
// only *reported* when it falls inside one of these periods -- outside one
// it is just someone alt-tabbing quickly, which must not raise a warning or
// badge the tray icon. Launching windows gets the longer period because the
// windows it creates take seconds to appear and self-activate.
static const DWORD kSuspectAfterRequestMs = 2000;
static const DWORD kSuspectAfterLaunchMs = 15000;

struct FocusAttempt {
    DWORD tick = 0;
    HWND target = nullptr;
    bool granted = false;
    const wchar_t* reason = L"";
    // Foreground-change queue only: whether a *denied* request of ours is
    // behind this change, which is the only thing that makes a churn burst
    // evidence of a highlighted window (see NoteForegroundChange).
    // `granted` is the equivalent for the request queue. Each queue leaves
    // the other's field at its default, which is why neither dump prints
    // the field it did not populate.
    bool deniedRequestBehind = false;
};

static std::deque<FocusAttempt> g_attempts;
static std::deque<FocusAttempt> g_foregroundChanges; // reuses the struct; `granted` unused here
static DWORD g_lastRequestTick = 0;
static const wchar_t* g_lastRequestReason = L"";
static bool g_lastRequestGranted = false;
static DWORD g_lastStormWarnTick = 0;
static DWORD g_suspectUntilTick = 0; // see kSuspectAfter*Ms
static const wchar_t* g_suspectReason = L"";
static FocusStormSnapshotFn g_snapshotHook = nullptr;

// GetTickCount wraps every ~49 days. Measuring elapsed time by subtracting
// unsigned DWORDs stays correct across that wrap; comparing raw tick values
// with `<` does not, so every deadline check here goes through these two.
static bool WithinMs(DWORD now, DWORD since, DWORD windowMs) { return (now - since) <= windowMs; }

static void OpenSuspectPeriod(DWORD now, DWORD durationMs, const wchar_t* reason) {
    g_suspectUntilTick = now + durationMs;
    g_suspectReason = reason;
}

// Signed difference, so this reads correctly on either side of a tick wrap:
// negative means the deadline is already behind us.
static bool InSuspectPeriod(DWORD now) { return (LONG)(g_suspectUntilTick - now) > 0; }

void SetFocusStormSnapshotHook(FocusStormSnapshotFn fn) { g_snapshotHook = fn; }

void DescribeWindowForLog(HWND hwnd, wchar_t* buf, size_t bufChars) {
    if (!buf || bufChars == 0) return;
    if (!hwnd) {
        _snwprintf_s(buf, bufChars, _TRUNCATE, L"hwnd=(null)");
        return;
    }
    if (!IsWindow(hwnd)) {
        _snwprintf_s(buf, bufChars, _TRUNCATE, L"hwnd=%p (dead)", hwnd);
        return;
    }
    wchar_t cls[80] = {};
    GetClassNameW(hwnd, cls, 80);
    wchar_t title[160] = {};
    GetWindowTextW(hwnd, title, 160);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    _snwprintf_s(buf, bufChars, _TRUNCATE, L"hwnd=%p class=[%ls] title=[%ls] pid=%lu iconic=%d visible=%d", hwnd,
                 cls, title, pid, IsIconic(hwnd) ? 1 : 0, IsWindowVisible(hwnd) ? 1 : 0);
}

// A denied request whose target took the foreground anyway (see
// FlashStopTimerProc) did not leave anything highlighted, so neither queue
// should keep it as evidence of one: the request queue's `granted` and the
// foreground queue's `deniedRequestBehind` are what the storm checks read.
static void MarkDenialLanded(DWORD tick, HWND target, const wchar_t* reason) {
    for (FocusAttempt& a : g_attempts)
        if (a.tick == tick && a.target == target) a.granted = true;
    for (FocusAttempt& a : g_foregroundChanges)
        if (a.target == target && a.deniedRequestBehind && a.reason == reason) a.deniedRequestBehind = false;
}

static void PruneOlderThanWindow(std::deque<FocusAttempt>& q, DWORD now, DWORD windowMs) {
    while (!q.empty() && !WithinMs(now, q.front().tick, windowMs)) q.pop_front();
}

static size_t DistinctTargets(const std::deque<FocusAttempt>& q) {
    size_t distinct = 0;
    for (size_t i = 0; i < q.size(); i++) {
        bool seenEarlier = false;
        for (size_t j = 0; j < i; j++) {
            if (q[j].target == q[i].target) {
                seenEarlier = true;
                break;
            }
        }
        if (!seenEarlier) distinct++;
    }
    return distinct;
}

// Emits the storm warning plus the full contents of the burst, so the log
// says which windows were involved and what asked for each -- that is what
// distinguishes "hover activation swept the HUD" from "five VS Code
// windows were launched at once" after the fact. Rate-limited to one
// warning per burst: a single sweep would otherwise warn again on every
// item after the third.
// `showGranted` exists because `granted` only means something for the
// request queue. The foreground-change queue reuses FocusAttempt without
// filling that field in, and printing it there produced a dump where every
// line read `granted=0` -- i.e. it described a run of perfectly successful
// activations as three denials, which is the exact signature of the bug
// this file is meant to catch. Actively misleading, so it is now omitted
// rather than printed as a hardcoded zero.
static void ReportStorm(const wchar_t* what, const std::deque<FocusAttempt>& q, DWORD now, DWORD windowMs,
                        bool showGranted) {
    if (g_lastStormWarnTick != 0 && WithinMs(now, g_lastStormWarnTick, windowMs)) return;
    g_lastStormWarnTick = now;

    LogWarn(L"focus storm: %ls -- %zu event(s) across %zu distinct window(s) within %lums. Several VS Code "
            L"windows may now be showing the highlighted wants-attention state in the taskbar.",
            what, q.size(), DistinctTargets(q), windowMs);
    for (const FocusAttempt& a : q) {
        wchar_t desc[400] = {};
        DescribeWindowForLog(a.target, desc, 400);
        if (showGranted)
            Log(L"focus storm:   -%lums reason=[%ls] granted=%d %ls", now - a.tick, a.reason, a.granted ? 1 : 0,
                desc);
        else
            Log(L"focus storm:   -%lums reason=[%ls] %ls", now - a.tick, a.reason, desc);
    }
    if (g_snapshotHook) g_snapshotHook(L"focus storm");
}

// Same burst, logged without raising a warning or badging the tray -- for
// the case where the burst provably did *not* produce the reported symptom
// (see the granted-only check in RequestForeground). Keeping the full dump
// means a sweep is still reconstructable from the log afterwards.
static void LogBenignBurst(const wchar_t* what, const wchar_t* why, const std::deque<FocusAttempt>& q, DWORD now,
                           DWORD windowMs, bool showGranted) {
    Log(L"focus burst: %ls -- %zu event(s) across %zu distinct window(s) within %lums, %ls; not reporting it as a "
        L"storm.",
        what, q.size(), DistinctTargets(q), windowMs, why);
    for (const FocusAttempt& a : q) {
        wchar_t desc[400] = {};
        DescribeWindowForLog(a.target, desc, 400);
        if (showGranted)
            Log(L"focus burst:   -%lums reason=[%ls] granted=%d %ls", now - a.tick, a.reason, a.granted ? 1 : 0,
                desc);
        else
            Log(L"focus burst:   -%lums reason=[%ls] %ls", now - a.tick, a.reason, desc);
    }
}

static bool AnyDenied(const std::deque<FocusAttempt>& q) {
    for (const FocusAttempt& a : q)
        if (!a.granted) return true;
    return false;
}

static bool AnyDeniedRequestBehind(const std::deque<FocusAttempt>& q) {
    for (const FocusAttempt& a : q)
        if (a.deniedRequestBehind) return true;
    return false;
}

// A refused SetForegroundWindow does not fail quietly. The system puts the
// target's taskbar button into the flashing wants-attention state instead,
// which is the entire user-visible symptom this file exists to explain: a
// VS Code taskbar thumbnail pulsing several times, on its own, moments
// after a HUD click that appeared to do nothing. One refusal is enough --
// the taskbar repeats the pulse a few times and then settles, so "it kept
// pulsing and then stopped" is a single denial, not a burst.
//
// The activation is already lost by the time we get here; leaving the pulse
// behind only makes a silent no-op look like the window is demanding
// attention. FLASHW_STOP is the documented way to clear that state and it
// works on windows owned by other processes. Cost of being wrong: if the
// target had genuinely asked for attention in the same instant, this
// cancels that too -- much the lesser annoyance of the two.
static void CancelTaskbarFlash(HWND target) {
    if (!target || !IsWindow(target)) return;
    FLASHWINFO fi = {};
    fi.cbSize = sizeof(fi);
    fi.hwnd = target;
    fi.dwFlags = FLASHW_STOP;
    FlashWindowEx(&fi);
}

// The highlight is not guaranteed to be applied before SetForegroundWindow
// returns, so cancelling purely inline can race it and lose. Cancelling a
// second time once the dust has settled covers that ordering and costs
// nothing when the first one already worked.
//
// Note what this deliberately is *not*: a retry of the focus request.
// Re-asking for the foreground behind the user's back would be this app
// fighting them for it; stopping a flash takes nothing away from anyone, so
// it is safe to repeat. A retry would not even help with the one denial
// that was ever common here -- a HUD click while the taskbar's thumbnail
// flyout (XamlExplorerHostIslandWindow) held the foreground: while that
// flyout is up, *nothing* aimed at another window is granted, however it is
// asked. That case is now avoided before the request is made, by letting
// the click activate the HUD and dismiss the flyout (project_list_hud.cpp,
// SetHudClickActivates), so a denial reaching this point is back to being
// the exception it is reported as.
static const UINT kFlashStopSettleDelayMs = 250;

// Everything the deferred verdict below needs about one refused request.
// The descriptions are copied rather than pointed at: the window can be
// gone by the time the settle pass runs, and the log line is more use with
// the title it had when it was asked for.
struct DeniedRequest {
    HWND target = nullptr;
    DWORD tick = 0;
    DWORD lastError = 0;
    bool weHeldForeground = false;
    const wchar_t* reason = L"";
    wchar_t targetDesc[400] = {};
    wchar_t beforeDesc[400] = {};
};
static std::unordered_map<UINT_PTR, DeniedRequest> g_flashStopTimers;

static void WarnFocusDenied(const DeniedRequest& d, const wchar_t* when) {
    LogWarn(L"focus denied: SetForegroundWindow for reason=[%ls] was refused (lastError=%lu, "
            L"weHeldForeground=%d) and the target %ls -- Windows put that window's taskbar button into the "
            L"flashing wants-attention state instead of activating it; cancelling that highlight. The "
            L"activation itself is lost, not retried. foreground was: %ls. target: %ls",
            d.reason, d.lastError, d.weHeldForeground ? 1 : 0, when, d.beforeDesc, d.targetDesc);
}

// The settle pass, which is also where a denial is finally judged.
//
// A refusal is not proof the activation was lost. SetForegroundWindow can
// return FALSE and the target still arrive as the foreground a moment
// later, which is what happened on 2026-12-10 at 13:49:04: the refused
// hud-click's own target was the very next `foreground ->` line in the log,
// inside the attribution window, and the app warned that a click had been
// dropped when nothing had been (see
// bugs/2026-12-11-focus-denied-that-landed.md). That is the same shape as
// the minimized-restore case below, so it gets the same treatment: wait
// the settle delay, then warn only if the window really did not come
// forward. Nothing is lost by waiting -- the flash is already cancelled
// inline, and 250ms earlier in the log changes nothing for a human reading
// it afterwards.
static void CALLBACK FlashStopTimerProc(HWND, UINT, UINT_PTR idEvent, DWORD) {
    KillTimer(nullptr, idEvent);
    auto it = g_flashStopTimers.find(idEvent);
    if (it == g_flashStopTimers.end()) return;
    DeniedRequest d = it->second;
    g_flashStopTimers.erase(it);
    CancelTaskbarFlash(d.target);
    // Logged because the effect is not otherwise observable: no Win32 call
    // reports whether a taskbar button is flashing (the same reason this
    // file exists at all), so this line is the only evidence the settle
    // pass ran. Cheap -- it happens only after a denial.
    Log(L"focus denied: taskbar highlight cancelled again after %ums (settle pass), hwnd=%p",
        kFlashStopSettleDelayMs, d.target);
    if (d.target && IsWindow(d.target) && GetForegroundWindow() == d.target) {
        Log(L"focus request reason=[%ls] was refused, but the target took the foreground within %ums anyway -- "
            L"the activation was not lost, so this is not reported as a denial. target: %ls",
            d.reason, kFlashStopSettleDelayMs, d.targetDesc);
        MarkDenialLanded(d.tick, d.target, d.reason);
        return;
    }
    wchar_t when[80] = {};
    _snwprintf_s(when, 80, _TRUNCATE, L"had not taken the foreground %ums later", kFlashStopSettleDelayMs);
    WarnFocusDenied(d, when);
}

// Thread timer (no window handle), matching ScheduleLabelUpdate in
// tracking.cpp -- the callback runs on this app's own message loop, so
// g_flashStopTimers needs no locking.
static void CancelTaskbarFlashAndJudgeAfterSettling(const DeniedRequest& denial) {
    CancelTaskbarFlash(denial.target);
    UINT_PTR id = SetTimer(nullptr, 0, kFlashStopSettleDelayMs, FlashStopTimerProc);
    // No timer means no deferred verdict, so report it now rather than
    // letting a dropped activation go unsaid.
    if (!id) {
        WarnFocusDenied(denial, L"could not be re-checked (no timer)");
        return;
    }
    g_flashStopTimers[id] = denial;
}

// A minimized target is the one case where a denial means nothing, and the
// reason the deferred path below exists. Restoring another process's window
// activates it -- but asynchronously: ShowWindow returns long before that
// activation reaches the foreground. A SetForegroundWindow in that gap is
// refused (this app is not foreground, and the target is not yet either),
// so the app warned that a click had been lost at the exact moment it was
// about to land: the very next line in the log was the target arriving as
// the foreground, with the click's own reason tag on it. See
// bugs/2026-11-02-focus-denied-on-minimized-restore.md.
//
// So restore, give that activation the same settle delay the flash-cancel
// uses, and only ask for the foreground if the window did not come forward
// on its own. Note that this is not a retry of a refused request, which
// this file deliberately never does -- at that point no request has been
// made at all.
static const UINT kRestoreSettleDelayMs = kFlashStopSettleDelayMs;

struct PendingRestoreActivation {
    HWND target = nullptr;
    FocusTargetKind kind = FocusTargetKind::ExternalWindow;
    const wchar_t* reason = L"";
    DWORD tick = 0;
};
static std::unordered_map<UINT_PTR, PendingRestoreActivation> g_restoreTimers;

static void CALLBACK RestoreSettleTimerProc(HWND, UINT, UINT_PTR idEvent, DWORD) {
    KillTimer(nullptr, idEvent);
    auto it = g_restoreTimers.find(idEvent);
    if (it == g_restoreTimers.end()) return;
    PendingRestoreActivation p = it->second;
    g_restoreTimers.erase(it);
    if (!p.target || !IsWindow(p.target)) return;

    if (GetForegroundWindow() == p.target) {
        Log(L"focus request reason=[%ls] granted by the restore itself within %ums -- the minimized target came "
            L"forward on its own, so no SetForegroundWindow was needed, hwnd=%p",
            p.reason, kRestoreSettleDelayMs, p.target);
        // Recorded with the tick of the restore, not of this callback, so a
        // sweep across several minimized items still groups as one burst.
        PruneOlderThanWindow(g_attempts, p.tick, kRequestBurstWindowMs);
        g_attempts.push_back({p.tick, p.target, true, p.reason});
        return;
    }
    Log(L"focus request reason=[%ls] -- the minimized target had not taken the foreground %ums after its restore, "
        L"asking for it now",
        p.reason, kRestoreSettleDelayMs);
    RequestForeground(p.target, p.kind, p.reason);
}

bool RequestForeground(HWND target, FocusTargetKind kind, const wchar_t* reason) {
    DWORD now = GetTickCount();
    HWND before = GetForegroundWindow();

    wchar_t targetDesc[400] = {};
    DescribeWindowForLog(target, targetDesc, 400);
    wchar_t beforeDesc[400] = {};
    DescribeWindowForLog(before, beforeDesc, 400);

    // Whether this app already holds the foreground is the single best
    // predictor of whether the call will be granted, and it is the piece
    // that cannot be reconstructed from the log afterwards -- capture it
    // before the call, not after.
    DWORD foregroundPid = 0;
    if (before) GetWindowThreadProcessId(before, &foregroundPid);
    bool weAreForeground = foregroundPid == GetCurrentProcessId();

    BOOL ok = SetForegroundWindow(target);
    DWORD lastError = ok ? 0 : GetLastError();
    HWND after = GetForegroundWindow();

    Log(L"focus request reason=[%ls] kind=%ls granted=%d lastError=%lu weHeldForeground=%d", reason,
        kind == FocusTargetKind::ExternalWindow ? L"external" : L"own-ui", ok ? 1 : 0, lastError,
        weAreForeground ? 1 : 0);
    Log(L"focus request   target: %ls", targetDesc);
    Log(L"focus request   before: %ls", beforeDesc);
    Log(L"focus request   after:  hwnd=%p%ls", after, after == target ? L" (== target)" : L" (NOT the target)");

    // The denial case is the one that produces the reported symptom, so it
    // gets a warning of its own rather than only counting toward a burst --
    // a single VS Code window left highlighted is still this app
    // misbehaving, and one occurrence never reaches kStormDistinctTargets.
    // The warning itself waits for the settle pass, which is what decides
    // whether the activation was really lost (see FlashStopTimerProc).
    if (!ok && kind == FocusTargetKind::ExternalWindow) {
        DeniedRequest denial;
        denial.target = target;
        denial.tick = now;
        denial.lastError = lastError;
        denial.weHeldForeground = weAreForeground;
        denial.reason = reason;
        wcsncpy_s(denial.targetDesc, targetDesc, _TRUNCATE);
        wcsncpy_s(denial.beforeDesc, beforeDesc, _TRUNCATE);
        CancelTaskbarFlashAndJudgeAfterSettling(denial);
    }

    g_lastRequestTick = now;
    g_lastRequestReason = reason;
    g_lastRequestGranted = ok != 0;
    if (kind == FocusTargetKind::ExternalWindow) OpenSuspectPeriod(now, kSuspectAfterRequestMs, reason);

    PruneOlderThanWindow(g_attempts, now, kRequestBurstWindowMs);
    g_attempts.push_back({now, target, ok != 0, reason});
    if (DistinctTargets(g_attempts) >= kStormDistinctTargets) {
        // A burst only produces the reported symptom via the denials in it:
        // a *granted* request activates the window instead of highlighting
        // it. Clicking briskly through three HUD items is an ordinary
        // gesture, and warning that "several windows may now be showing the
        // highlighted wants-attention state" when all three were granted is
        // simply untrue -- it badges the tray for normal use and devalues
        // the warning when it is real. The burst is still logged either way.
        const wchar_t* what = L"this app asked to activate several different windows in quick succession";
        if (AnyDenied(g_attempts)) ReportStorm(what, g_attempts, now, kRequestBurstWindowMs, true);
        else
            LogBenignBurst(what, L"all granted, so no window was left highlighted", g_attempts, now,
                           kRequestBurstWindowMs, true);
    }
    return ok != 0;
}

bool RequestForegroundRestoringIfMinimized(HWND target, FocusTargetKind kind, const wchar_t* reason) {
    if (!target || !IsWindow(target)) return false;
    if (!IsIconic(target)) return RequestForeground(target, kind, reason);

    DWORD now = GetTickCount();
    ShowWindow(target, SW_RESTORE);

    // Attribution for the foreground change the restore is about to
    // produce, set up front because that change arrives within
    // milliseconds -- long before the settle pass below confirms it.
    // Without this the trace calls it `source=external (not this app)` and
    // files it in the churn queue as a window fighting for the foreground,
    // when it is this app's own gesture succeeding.
    g_lastRequestTick = now;
    g_lastRequestReason = reason;
    g_lastRequestGranted = true;
    if (kind == FocusTargetKind::ExternalWindow) OpenSuspectPeriod(now, kSuspectAfterRequestMs, reason);

    wchar_t targetDesc[400] = {};
    DescribeWindowForLog(target, targetDesc, 400);
    Log(L"focus request reason=[%ls] kind=%ls deferred: restored a minimized target, waiting %ums to see whether "
        L"its own activation takes the foreground before asking. target: %ls",
        reason, kind == FocusTargetKind::ExternalWindow ? L"external" : L"own-ui", kRestoreSettleDelayMs,
        targetDesc);

    UINT_PTR id = SetTimer(nullptr, 0, kRestoreSettleDelayMs, RestoreSettleTimerProc);
    // No timer means no second chance to ask, so ask now rather than
    // silently dropping the activation.
    if (!id) return RequestForeground(target, kind, reason);
    g_restoreTimers[id] = {target, kind, reason, now};
    return true;
}

void NoteForegroundChange(HWND hwnd, bool isTrackedVSCodeWindow) {
    DWORD now = GetTickCount();
    bool ours = g_lastRequestTick != 0 && WithinMs(now, g_lastRequestTick, kAttributionWindowMs);

    wchar_t desc[400] = {};
    DescribeWindowForLog(hwnd, desc, 400);
    Log(L"foreground -> %ls tracked=%d source=%ls", desc, isTrackedVSCodeWindow ? 1 : 0,
        ours ? g_lastRequestReason : L"external (not this app)");

    // Rapid churn *between VS Code windows* is its own signature, distinct
    // from the request burst above: it is what a storm looks like when the
    // activations came from VS Code itself (several windows launching at
    // once) rather than from any SetForegroundWindow call of ours.
    if (!isTrackedVSCodeWindow) return;

    // Which is why a change that is simply one of our own *granted*
    // requests taking effect does not belong in this queue at all -- that
    // is the window we just successfully activated arriving, not a window
    // fighting for the foreground. Recording it anyway is what made
    // clicking through four HUD items at roughly one per second raise a
    // storm: four granted activations, four attributed foreground changes,
    // three distinct windows inside the 5s window, and every click
    // re-opening the 2s suspect period that gates the warning. Ordinary
    // use, warned about and badged on the tray.
    //
    // Denied requests are deliberately still recorded: those do not move
    // the foreground, so a change arriving after one came from somewhere
    // else and is exactly what this detector is for. Changes with no
    // request behind them -- the window-launch case -- are
    // recorded too, so the burst is still dumped in full, but they no
    // longer warn on their own: see the evidence check further down.
    if (ours && g_lastRequestGranted) return;

    // Having survived that early return, an attributed change is by
    // construction one whose request was *denied* -- which is the one thing
    // in this queue that proves a window really was left highlighted. An
    // unattributed one carries no such evidence; see the check below.
    PruneOlderThanWindow(g_foregroundChanges, now, kForegroundChurnWindowMs);
    g_foregroundChanges.push_back({now, hwnd, false, ours ? g_lastRequestReason : L"external", ours});
    if (DistinctTargets(g_foregroundChanges) < kStormDistinctTargets) return;

    // Only warn while something this app did could still explain it.
    // Outside a suspect period, three VS Code windows taking the foreground
    // in five seconds is just someone alt-tabbing quickly -- warning on
    // that would badge the tray icon during ordinary use and drown out the
    // real thing. Every change is logged above either way, so a stretch of
    // churn stays visible in the log even when it is not ours.
    if (!InSuspectPeriod(now)) {
        Log(L"foreground: %zu VS Code window(s) took the foreground within %lums, but nothing this app did can "
            L"explain it -- not reporting it as a storm",
            DistinctTargets(g_foregroundChanges), kForegroundChurnWindowMs);
        return;
    }
    wchar_t what[300] = {};
    _snwprintf_s(what, 300, _TRUNCATE, L"the foreground bounced between several VS Code windows after [%ls]",
                 g_suspectReason);

    // The same rule the request burst above applies, and for the same
    // reason: only a *denied* activation highlights anything. It matters
    // more here, because of what this queue is made of. Every entry is an
    // EVENT_SYSTEM_FOREGROUND notification, and that event fires when a
    // window *becomes* the foreground -- so each entry is, by definition, an
    // activation that succeeded. A window that lost the race never becomes
    // foreground and therefore never appears here at all. The queue is a
    // list of the windows that provably did *not* flash, which makes churn
    // on its own incapable of evidencing the symptom, however fast it is.
    //
    // Left unchecked that warned on every launch of several favourites (the
    // former Open All):
    // opening five windows had them take the foreground one after another,
    // all five granted, no request of ours involved and nothing denied
    // anywhere in the run -- and the app then reported the very windows it
    // had just watched come forward as "may now be showing the highlighted
    // wants-attention state", badging the tray on an ordinary launch.
    //
    // What is deliberately given up: a launched window that really was
    // refused the foreground stays invisible, because nothing observable
    // reaches this app when that happens. That is a blind spot either way --
    // warning unconditionally is not detection of it, just a constant. The
    // burst is still dumped in full, so the log is no less reconstructable.
    if (!AnyDeniedRequestBehind(g_foregroundChanges)) {
        LogBenignBurst(what, L"every one of them was a window successfully taking the foreground, so none of them "
                             L"was left highlighted",
                       g_foregroundChanges, now, kForegroundChurnWindowMs, false);
        return;
    }
    ReportStorm(what, g_foregroundChanges, now, kForegroundChurnWindowMs, false);
}

void NoteWindowLaunchRequest(const wchar_t* reason, size_t count) {
    if (count == 0) return;
    // Not a warning on its own -- opening a VS Code window is a feature.
    // It is logged so the taskbar
    // highlighting that naturally follows is attributable to it, since
    // those windows request the foreground themselves and nothing here
    // would otherwise appear in the log at all.
    Log(L"window launch reason=[%ls] count=%zu -- each new VS Code window requests the foreground itself; the "
        L"ones that lose that race highlight their own taskbar buttons",
        reason, count);
    OpenSuspectPeriod(GetTickCount(), kSuspectAfterLaunchMs, reason);
    if (count >= kStormDistinctTargets) {
        Log(L"window launch: %zu at once is enough to leave several VS Code windows highlighted in the taskbar "
            L"without this app calling SetForegroundWindow at all",
            count);
    }
}
