# vscode-border

Draws a colored border around every VS Code window so you can tell windows
apart at a glance. Each window gets its own color, assigned automatically.

![Four VS Code windows, each with a distinct colored border](assets/demo.png)

## How it works

Each VS Code top-level window gets its own lightweight, click-through,
layered popup window painted as a hollow colored rectangle just outside the
target window's bounds. The overlay tracks its target's position, size,
Z-order, and visibility via `SetWinEventHook` (mainly
`EVENT_OBJECT_LOCATIONCHANGE`) -- no polling/redraw loop while idle. A slow
timer (`rescan_interval_ms` in `config.ini`) exists only as a safety net for
any missed event.

This means it works regardless of Windows theme/personalization settings,
and even when a window is maximized (the frame just gets clipped at whatever
screen edge the window is flush against).

For the non-obvious design decisions behind this (Z-order gotchas, why a
custom overlay instead of Windows' native border-color API, why there's
still a periodic rescan and what alternatives were considered), see
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). For measured CPU/RAM/handle
numbers and the optimizations that came out of them, see
[docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Install

Requires the WinLibs MinGW-w64 g++ toolchain (installed via
`winget install BrechtSanders.WinLibs.POSIX.UCRT`). Then, from the repo:

```
deploy.cmd
```

That builds, uninstalls and installs in one go -- all an update needs. It is
the only thing you run by hand; `build.cmd`, `install.cmd` and
`uninstall.cmd` are the individual steps, for when you want just one of them.
Deployment follows the [App deployment standard
v2.5](https://github.com/dgtvan/local-app-deployment-strategy); see
[Deployment](#deployment) below for the folders, the start-at-sign-in entry
and what the scripts will and won't do.

The build produces `dist\vscode_border.exe` and `dist\vscb.exe` (both
statically linked -- no MinGW runtime DLLs needed), the Claude Code hook
script and `config.default.ini`. The install copies all four into the app
folder.

## Run

It starts at sign-in and right after an install, and is also in the Start
Menu as **VS Code Border**. Nothing else needs doing.

It runs in the background with a tray icon (right-click for **Close All
Windows** / **Restart All Windows** / **Hide Borders and Hub** / **Reload
Config** / **Open Config** / **Open Log Folder** / **Capture Diagnostic
Snapshot** / **Exit**). **Close All Windows** asks for confirmation, then
closes every VS Code window (VS Code still prompts about unsaved changes).
**Restart All Windows** asks the same, then closes every window and, once VS
Code has exited, opens each folder again as the [assistant
profile](#claude-profiles) it was running -- a full VS Code restart, e.g. to
pick up a changed environment. A window that's still open a minute later
(its close was cancelled at the unsaved-changes prompt) is left as it is;
the confirmation lists any window whose folder isn't known, which closes
but can't come back.
**Hide Borders and Hub** is a checkable toggle that quickly hides
every border overlay and the project list HUD together; it isn't saved, so
the next launch shows everything again (to turn one off for good, use its
flag in `config.ini`, e.g. `show_project_list=false`).

When a border is drawn wrong (often on a particular monitor setup) and you
don't have time to dig in, pick **Capture Diagnostic Snapshot** *before*
hiding the borders. About half a second later it saves
`<data>\logs\snapshots\snapshot_<timestamp>\` and shows a balloon (click it to
open the folder). The folder holds a screenshot of the whole desktop in
physical pixels (`screen.png`), a `report.txt` with every monitor's
rect/work area/DPI scaling/display mode, the taskbars, this app's DPI
awareness, and, for each tracked window, its window/DWM-frame/overlay rects
both as the app sees them and physically, the border gap on each side, the
z-order, and border-color pixel samples read from the screenshot (with
anything covering the border called out). It also copies `config.ini` and
the current session's log. Snapshots aren't pruned with the logs.

If something unexpected happens during a run (e.g. a VS Code window's
title doesn't match any recognized shape -- see [Getting the repo/branch
label](#getting-the-repobranch-label-instead-of-just-the-folder-name)), the
tray icon gets a small yellow "!" badge and its tooltip changes to say
so. **Open Log Folder** jumps straight to the current session's log file
under `<data>\logs\` (set `verbose_logging=true` in `config.ini` for full
per-event tracing on top of that). Every launch starts a new file rather
than overwriting the last one -- so closing the app (even by accident) never
loses whatever was already logged -- named
`vscode_border_<session-start-timestamp>_<part>.log`; a long-running
session gets a new part once a day (and, as a safety net, if a single part
grows past 5 MB) without losing the rest of that session's history, and
files sharing the same `<session-start-timestamp>` prefix are all part of
the same run, in `part` order. Files older than 14 days are deleted
automatically on the next startup. The warning badge only ever reflects
the current run -- restarting the app is what clears it (past runs' logs
are still there under `<data>\logs\` to look at, they just don't affect the
badge).

## Deployment

VS Code Border follows the [App deployment standard
v2.5](https://github.com/dgtvan/local-app-deployment-strategy). It is a
**resident** app (standard 1.4): it has to be running to draw the borders and
the hub, so it starts at sign-in.

| What | Where |
|---|---|
| App folder (replaced on every install) | `%LOCALAPPDATA%\VanDang\VSCodeBorder\app\` |
| Data folder (never touched by the scripts) | `%LOCALAPPDATA%\VanDang\VSCodeBorder\data\` |
| Build output | `dist\` (gitignored) |
| Start at sign-in | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, value `VSCodeBorder` |
| Start Menu | `VS Code Border.lnk` |

Both the Run value and the shortcut run
`"<app folder>\vscode_border.exe" --data-dir "<data folder>"`. The app has no
default data folder: started without `--data-dir` it shows an error popup and
exits, so running the exe by hand is a deliberate act. A test run can point at
a scratch folder (`dist\vscode_border.exe --data-dir <scratch folder>`)
without touching the installed app's data. A second launch exits silently; the
first one keeps running.

Everything the app writes is in the data folder -- `config.ini`, the logs, the
aliases, notes, favourites, hub order, recents, window-profile assignments and
the Claude Code status files. The app creates all of it itself on every start,
including seeding `config.ini` from the `config.default.ini` shipped in the app
folder the first time. The scripts never write there, so an uninstall keeps it
all and prints its path.

`install.cmd` and `uninstall.cmd` ask the app to close rather than killing it.
The app is **busy**, and refuses, while a **Restart All Windows** batch is in
flight -- VS Code windows have been closed and not opened again yet, and ending
the app there would leave them closed. Either wait for it to finish, or pass
`-Force`.

### Moving data from an older install

Before the deployment standard, the app ran straight out of the repo's `bin\`
folder and kept its data there. The install can't move that itself (the
scripts never write in a data folder), so do it once, by hand, with the app
closed: copy everything from `bin\` that isn't a build artefact -- `config.ini`,
`favourites.ini`, `hub_items.ini`, `label_aliases.ini`, `notes.ini`,
`note_popover.ini`, `note_templates.ini`, `project_list_hud_positions.ini`,
`recents.ini`, `vscode_installs.ini`, `window_profiles.ini`,
`window_title_state.ini`, `claude_hooks_installed.ini`, `logs\`,
`claude_status\` and any icon folder of your own that `config.ini` points at
(e.g. `account_icons\`; the `profile-icons\` sets ship with the build, so a
`profile_<N>_icon` of `..\assets\profile-icons\...` becomes
`profile-icons\...`) -- into
`%LOCALAPPDATA%\VanDang\VSCodeBorder\data\`. Then run `deploy.cmd`. Skipping
this just starts the app on a fresh data folder; the old `bin\` is left where
it is either way, and `install.cmd` removes the old `VSCodeBorderApp`
start-at-sign-in entry that pointed at it.

## Configuration

Edit `config.ini` in the [data folder](#deployment) (seeded from
`config.default.ini` in the app folder the first time the app starts):

| Key | Meaning |
|---|---|
| `thickness` | Border width in pixels, drawn just outside each window. |
| `opacity` | 0 (invisible) - 255 (fully opaque). |
| `rescan_interval_ms` | Safety-net rescan interval; new/closed windows are normally detected instantly. |
| `colors` | Comma-separated `RRGGBB` hex colors, assigned round-robin to windows. |
| `show_label` | Show the folder/repo name as a label chip inside the border's top-left corner (`true`/`false`). |
| `show_project_list` | Show an interactive project list HUD in a band reserved directly above the taskbar, using the same labels/colors as the border chips; includes minimized windows so it doubles as a restore list (`true`/`false` -- see below). |
| `project_list_fixed_match_taskbar` | Paint the hub's whole reserved band to look like the taskbar (`true`), or leave its empty part showing the desktop (`false`). Default `true`. |
| `project_list_opacity_normal` | Project list HUD opacity when no item is hovered: 0 (invisible) - 255 (fully opaque). |
| `project_list_opacity_hover` | Project list HUD opacity for the currently hovered item: 0 (invisible) - 255 (fully opaque). |
| `project_list_activate_on_hover` | Temporarily activate the matching VS Code window when hovering a project-list item (`true`/`false`, default `false`). |
| `recent_folder_count` | How many folders the "+" button's **Recent** submenu lists, 1-50. Folders that no longer exist are left out first, so this is the most it can show. Default `10`. |
| `label_height` | Label chip height in pixels. |
| `label_font_size` | Label text font size in points. |
| `label_text_color` | Label text color: a hex `RRGGBB` color, or `auto` to pick black/white based on contrast against the border color. Default `000000` (black). |
| `label_alias_format` | Border label text for a window with an alias (see [aliases](#project-list-hud-aliases)), using the tokens `<Alias>` and `<Branch>`, e.g. `<Alias> - <Branch>` (default) or just `<Alias>`. Outside a git repo a format using `<Branch>` shows just the alias. The project list HUD always shows just the alias. |
| `ai_indicator_enabled` | Show the AI status indicator on project list HUD items (`true`/`false` -- see below). Default `true`. |
| `ai_indicator_provider` | Comma-separated AI services to source it from: `claude` and `codex` (implemented), and/or `copilot` (reserved, not yet implemented). Default `claude,codex`. |
| `ai_indicator_color_working` / `_attention` / `_waiting` | Hex `RRGGBB` colors for the 3 states -- see below. |
| `ai_indicator_border_color` | Indicator border color: `auto` (black/white by contrast) or a fixed hex `RRGGBB`. Default `auto`. |
| `ai_cli_terminal` | Which terminal an [AI CLI launch](#ai-cli-launches) opens in: `auto` (Windows Terminal when installed, else a console window), `windows-terminal`, or `cmd`. Default `auto`. |
| `ai_cli_track_terminals` | Give a terminal the hub launched its own border and hub item (`true`), or leave the launch untracked (`false`) -- see [Tracked CLI terminals](#tracked-cli-terminals). Only hub-launched terminals are ever tracked. Default `true`. |
| `usage_meter_enabled` | Show usage rings at the right end of the project list HUD (`true`/`false` -- see [Claude usage rings](#claude-usage-rings) and [Codex usage rings](#codex-usage-rings)). Default `true`; also the master switch for Codex rings. |
| `usage_meter_refresh_minutes` | How often to re-read Claude and enabled Codex usage, in minutes (1-60). Default `5`. |
| `default_profile` | The account a VS Code window falls back to when nothing else identifies it (no launch of this app's, no live Claude IDE lock, and a folder VS Code associates with no configured account). Takes the same selector as the CLI's `--profile`: an account's `_key`, its `_name`, or `slot:<N>`. Empty (the default) leaves such a window on no account. Also writes that account's VS Code profile into VS Code's own `window.newWindowProfile`, so both sides decide that case the same way -- see [Folders VS Code pins to the wrong profile](#folders-vs-code-pins-to-the-wrong-profile). |
| `profile_<N>_type` / `_profile_path` | Ten shared assistant account slots: `Claude`, `Codex`, or `None`. Empty type or path means no assistant. Paths are explicit absolute folders; no implicit default account. See [Assistant profiles](#assistant-profiles). |
| `profile_<N>_name` / `_icon` / `_color` / `_ring_badge` | Shared names, image/base64 icons, ring background colors and badge visibility. A relative `_icon` path is looked for beside `config.ini` first, then in the [app folder](#deployment), where the `profile-icons\` sets that ship with the build live. |
| `profile_<N>_usage_enabled` | Show this account's usage rings (`true`/`false`, empty defaults to `true`). `usage_meter_enabled` is the master switch. |

After editing, use the tray icon's **Reload Config** to apply changes
without restarting -- except for `colors`, which only takes effect on the
next launch (windows already tracked keep the color they were assigned).

## Project list HUD

An interactive strip of your open VS Code windows, docked directly above
the taskbar -- using the same labels and colors as the border chips, so you
can find and switch between windows at a glance. It includes minimized
windows, so it doubles as a restore list. Enable it with
`show_project_list=true`. A plain right-click on an item opens a context
menu (**Note**, **Restart**, **Reopen As**, **Copy Directory Path** / **Open Directory in
File Explorer** for the window's folder, **Fit to Screen**, **Set Alias**, **Add to Favourites** and **Close Window**
-- see below).

![The hub band above the taskbar: project chips on the left, usage rings on the right](assets/hub-bar.png)

The whole band, end to end. On the left, one chip per open VS Code window
in the window's own border color, each with its assistant-profile badge, its
alias or repo/branch label, and its AI status square; after the last chip
comes the `+` button for opening another window. At the right edge, next to
the clock, sit the [usage rings](#claude-usage-rings) -- one twin ring per
configured Claude or Codex account. Everything between them is empty band,
painted to match the taskbar; that middle stretch is cut out of this
screenshot (the `...`), which is why the two ends look closer together than
they are on screen.

Every chip is the same width, so a label too long to fit is drawn cut off
with an ellipsis. Hovering such an item for a moment shows its label in
full, in a small tooltip just above the band -- the same tooltip the
[usage rings](#claude-usage-rings) use. An item whose label already fits
gets none, since it would only repeat what the chip is showing.

### Project list HUD position

The HUD registers as a desktop toolbar
(an "AppBar", the same mechanism docked toolbars use) on the bottom edge of
the primary monitor. Windows reserves a band `label_height` pixels tall
directly above the taskbar for it and shrinks the desktop work area to
match, so maximized windows stop above the band instead of covering the
HUD. The band stays reserved while the app runs, even with no VS Code
windows open, so maximized windows don't jump each time one opens or
closes.

Inside the band, Ctrl+left-click-dragging either edge resizes the HUD,
and Ctrl+left-click-dragging the middle slides it sideways -- it just
can't leave the band. That placement is remembered per monitor scenario
(see below). The HUD hides while a fullscreen app (a game, a fullscreen
video) is up. Exiting the app, setting `show_project_list=false` or the
tray's **Hide Borders and Hub** releases the band.

With `project_list_fixed_match_taskbar=true` (the default), the rest of the
band is painted to look like the taskbar, so the band reads as an extension
of it instead of a strip of wallpaper. Rather than guessing from theme
settings, it copies what the taskbar actually shows on screen -- a thin row
of pixels just inside its top edge, one color per column -- so it follows
dark/light mode, accent color, transparency, Windows 10 vs. 11, and
taskbar restyling tools on its own. A solid taskbar gives a solid band; a
translucent one gives the blurred wallpaper's colors column by column. The
taskbar's own top edge (a 1px border line on Windows 11) is copied too, as
the band's top border -- the band is 1px taller for it, with the HUD
sitting below it the way the taskbar's icons sit below the taskbar's line. That
is a snapshot, not a live blur: it's refreshed every 30 seconds and shortly
after any theme, accent or wallpaper change (never while the mouse is over
the taskbar, so a hover highlight isn't copied). With an auto-hide taskbar
there's nothing to copy, so it falls back to plain dark or light, per the
Windows theme.

### Project list HUD ordering

Plain left-click-and-hold on an item (as
opposed to a plain click, which activates its window) drags it to a new
position: as you move it, the other items shift live to open a gap at the
candidate drop spot, and the item you're dragging floats above them,
following the cursor, so you can always tell exactly where it'll land
before you let go. Windows that appear for the first time are appended at
the end until you place them. The order is matched by label text (same
caveat as aliases: two windows sharing an identical label are kept
adjacent to each other, not independently ordered, and a `(no folder)`
window keeps its place only while it stays open). An item can be dropped
anywhere in the list, and a [favourite](#project-list-hud-favourites-and-recent-folders) is
ordered like any other item -- being one only adds its star, it doesn't
move it.

The order is saved, in `hub_items.ini` next to `config.ini`, and applies
again whenever the same projects are open -- including after the app
restarts, which used to reshuffle the hub into whatever order the windows
happened to be tracked in. A place in that order belongs to the projects
that are open: closing a window gives up its project's place, so opening
any project again -- a new one, a favourite, or one from Recent -- appends
its item to the end of the hub rather than dropping it back into the middle
of the list. (Across a restart the same projects are open again, so they all
get their places back.) The file keeps the last 100 projects; a
`(no folder)` window is never stored, since it has no stable name to store
it under.

The same file also remembers **which palette colour each project is on**, so
a project's border and hub item keep their colour across a restart instead
of being recoloured from a random starting point in the palette each time. A
project is remembered on the colour it first got; if that colour is already
taken when its window opens (two projects can only share a colour once the
palette runs out), that window takes another one for this run and keeps its
remembered colour for later. Both halves of the file are keyed by the same
label text as aliases and the drag order, so a project that opens to a
different label -- a repo on another branch, say -- counts as a different
project. Delete `hub_items.ini` to start over.

### Project list HUD item context menu

Right-clicking a HUD item (or its border label chip -- both act on the same
window) opens a menu of everything you can do with that window's project,
grouped top to bottom: note, reopen, AI CLI, directory actions, alias
actions, favourites, close.

![Context menu on a HUD item, showing the directory, alias and favourites groups](assets/item-menu.png)

- **Note** opens a scratch pad for that project -- see
  [notes](#project-list-hud-notes) below. It sits at the top because, unlike
  everything under it, it's about the project rather than about the window.
- **Restart** closes the window and opens the same folder again as the
  account it already runs -- the per-window form of the tray's **Restart All
  Windows**, with the same close-then-reopen rules as **Reopen As** below
  (no confirmation: it's one window). It's left off when the window's
  account isn't known, since the window would otherwise come back as
  **None**.
- **Reopen As** is a submenu of the other [assistant profiles](#assistant-profiles)
  (every configured one but the window's own): picking one closes the
  window (VS Code still asks about unsaved changes) and, once it's gone,
  opens its folder again in a new window as that profile -- not before,
  since VS Code keeps one window per folder and would just bring the old
  one forward. If the window is still open a minute later (the close was
  cancelled), nothing is reopened. The submenu is omitted when there is no
  other configured account. On a [CLI terminal item](#ai-cli-launches),
  which has no window to reopen, **Open in VS Code As** takes this
  place instead: a submenu of every configured account that opens the
  terminal's folder in VS Code, leaving the terminal running.
- **Open in CLI** starts a terminal CLI session in this window's folder
  -- see [AI CLI launches](#ai-cli-launches). It's a submenu of the
  assistant accounts, this window's own included: unlike **Reopen As** this
  doesn't touch the window, it just opens a terminal beside it. Left off for
  a window whose folder isn't known.
- **Copy Directory Path** puts the window's open folder on the clipboard as
  plain text.
- **Open Directory in File Explorer** opens that folder in a new Explorer
  window. If the folder no longer exists (a worktree deleted while its
  window stayed open, say) nothing opens -- Explorer would otherwise
  silently show its Home view instead.
- **Fit to Screen** brings the window back onto its monitor when it has
  ended up bigger than the screen or partly off it (after plugging in or
  unplugging a monitor, say): it un-maximizes it, sizes it to 75% of the
  screen's width and height (not counting the taskbar) and centers it, on
  whichever monitor most of the window is on.
- **Set Alias...** / **Clear Alias** rename how the window displays -- see
  [aliases](#project-list-hud-aliases) below.
- **Add to Favourites** / **Remove from Favourites** save or drop that
  folder from the "+" button's favourites menu -- see
  [favourites](#project-list-hud-favourites-and-recent-folders) below.

Right-clicking the border label chip gives exactly the same menu, acting on
the same window, whether or not the hub itself is on (`show_project_list`).
The one difference is where the things the menu opens appear: **Set
Alias...** opens its edit box over the chip rather than over the hub item,
and **Note** opens its popover just above the chip instead of above the
hub's band. A left-click-and-hold on the chip still drags the window, so the
menu only opens on a release of the right button over the chip itself.

The directory and favourites groups act on the folder the window actually
has open -- a worktree or a subdirectory of a repo, not the repo's root --
which is resolved to a real absolute path via the same workspaceStorage
lookup the AI status indicator and worktree name substitution use. When
several folders VS Code has opened share that folder's name (every repo's
`src`, say), the one inside the window's repo wins, then the one VS Code
used most recently. When VS Code
hasn't recorded a folder for that window (a multi-root workspace, for
instance), there's nothing for those items to act on, so both groups are
left off entirely rather than shown greyed out, leaving just the alias
group. **Clear Alias** likewise only appears once the item actually has an
alias.

### Project list HUD notes

**Note** on an item's right-click menu -- the first item there, since it's
about the project rather than about the window -- opens a popover above the
hub: one large text box holding whatever you want to keep against that
project: what you were in the middle of, a ticket number, a command you keep
forgetting.

There is no Save button. Every edit is kept in memory as you make it, and
the note is written to disk in one go once you've been idle for 5 seconds,
so a burst of typing costs one write rather than dozens and an untouched
note writes nothing at all. It's also written whenever the popover loses
focus and again when it closes, so stopping to do something else, or
shutting the popover, puts it on disk immediately rather than waiting out
the idle delay. The gap that batching leaves is small but real: if the
machine dies mid-sentence, up to the last 5 seconds of typing was only ever
in memory.

**Close** (or Escape, or the window's X) shuts it. If the text can't be
saved -- the write failed, or the text box couldn't be read to save from --
closing asks first, with "keep it open so I can copy the text out" as the
default answer, rather than discarding anything quietly or trapping you in a
popover that won't close.

### Note checklists

A `[ ]` or `[x]` anywhere in a note is a checklist item, and **clicking the
marker** ticks or unticks it:

```
[x] ask for the staging credentials
[ ] rerun the import once they land
    [ ] indented under it, with Tab
ring the vendor back          [ ]
[x] two on one line [ ] also works
```

It doesn't have to lead the line -- put it at the end, or several on one
line, with any mix of spaces and tabs around it. The one restriction is that
a marker starts the line or follows whitespace, so the brackets in
`array[x] = 1` aren't a checkbox. Neither is anything other than a space or
an `x` between them: `[1] see below` and `[-] maybe` are ordinary text.

Only the three-character marker is clickable -- the cursor turns into a hand
over it, the way it does over a link. Clicking the item's own text just
places the caret, so reading or editing a checklist never ticks something
off by accident.

**Tab** indents and **Shift+Tab** outdents (a tab, or up to four spaces off a
space-indented line). The popover is a plain window rather than a dialog, so
Tab is free to indent instead of moving focus; Ctrl+Tab is left as the way
out to the buttons, along with Escape and the mouse. The tab stops are a
quarter inch, half what both text boxes use by default: a note is an outline
of short lines, where the default jump pushes the text most of the way
across the popover for one level of nesting.

**Enter** on a checklist item starts the next one, indented to match, so a
list is typed without retyping the marker. Pressing it on an item with
nothing in it takes the marker off instead, which is how a list ends.
**Ctrl+L** turns the line the caret is on into a checklist item, or takes
the marker off one that already starts with it -- a checkbox without typing
brackets. Both work from the marker that *leads* the line: one at the end of
a line of prose is a checkbox to click, not a list to continue.

All of it -- the clickable markers, Tab, Enter and Ctrl+L -- works the same
in the **Text put into the note** box of the note template editor (tray >
**Note Templates...**), which is where a standing checklist is usually
written. Tab there would otherwise move focus to the next control, so the
body box claims it; Ctrl+Tab still moves focus, in both places.

Ticking an item is saved immediately rather than after the idle delay, and
counts as one step for **Undo** below. Nothing about the format is special
to this app: the note stays plain text in `notes.ini`, a note template can
carry a ready-made checklist, and the text reads the same anywhere you
paste it.

### Undoing a note

**Undo** steps the note back to how it was before your last edit, and keeps
stepping back each time you press it. The history is the popover's own: it
starts when you open the note and is gone when you close it, so Undo offers
this session's edits, not a log of the note over time.

A run of typing collapses into one step, so Undo gives back a phrase rather
than a character at a time, while anything that replaces the note at a
stroke -- filling it from a template, or another Undo -- is always its own
step. The oldest entry kept is always the note exactly as it was when you
opened the popover, however much you type afterwards, so there is a way back
to where you started even after a long session. Undo is greyed out when
there's nothing to go back to.

This is separate from the text box's own Ctrl+Z, which still works for
ordinary typing. Undo deals in whole versions of the note, including the one
a template replaced -- which the control's own undo doesn't cover, since
that text was put in by the app rather than typed.

URLs are picked out as you type and drawn as links -- blue and underlined.
**Ctrl+left-click** a link to open it in your browser; a plain click just
places the caret, as it does anywhere else in the text, so clicking around a
note full of links never launches anything by accident. Only `http://` and
`https://` open, plus a bare `www.` host, which gets `https://` put in
front. Anything else a URL detector might offer -- `file:`, or some other
scheme a local program has registered -- is recognized as a link but not
opened, since "open whatever this text says" is a bigger promise than a
scratch pad needs to make.

The text box is a Rich Edit control, which is what makes the link styling
and detection possible -- a plain text box cannot style part of its text. If
`Msftedit.dll` can't be loaded for any reason, the popover falls back to a
plain text box: notes still work exactly as described, just without links,
and the log line for the note says `links off (plain box)`.

The popover is resizable, and the size you leave it at is remembered -- for
every project, not per note -- so it reopens the way you sized it, this run
and after a restart. It opens centred over its own item and clamped to that
monitor's work area, so a size saved on a larger screen can't put it
off-screen. Only one popover is open at a time: opening a note for another
project saves and closes the previous one.

Notes live in `notes.ini` next to `config.ini` (and the popover's size in
`note_popover.ini`), one line per project with line breaks escaped, keyed the same way as
[aliases](#project-list-hud-aliases) -- so a note follows that folder/repo
across window and app restarts, and two windows that display the identical
label share one note. A window with no folder open at all has no stable key
to file a note under, so its note is kept only while that window is tracked
and never written to disk. Notes are written via a temporary file and a
replacing rename, so an interrupted save can't truncate the notes already
there.

### Project list HUD aliases

Right-click any item (or its border label chip -- same underlying label)
and choose **Set Alias** to rename how it displays, without touching the
actual folder/repo/branch. The item's text (or the chip, when the menu came
from there) turns into an editable box in
place -- type the new name and press Enter (or click elsewhere) to save it,
or Escape to cancel; clearing the text back to empty removes the alias.
Once an item has an alias, the same menu also offers **Clear Alias**, which
removes it immediately without opening the edit box. The HUD item shows the
alias alone; the border label chip shows it per `label_alias_format`
(default `<Alias> - <Branch>`, so the branch stays visible). Aliases are matched by
the label's exact text, so if two windows ever happen to produce the
identical label, aliasing one aliases both. Stored in `label_aliases.ini`
next to `config.ini`, and re-read on **Reload Config** as well as at
startup.

Another program can set the same aliases: `vscb alias set <folder> <alias>`,
`vscb alias clear <folder>` and `vscb alias list`, or `--alias` on
`vscb open` to name a folder's project as it is opened -- see
[the CLI](#the-cli-vscbexe). It is the same alias either way: the folder need
not be open, and a CLI-set alias shows in this menu and can be changed or
cleared here like any other.

The exception is a window with no folder open at all (shown as
`(no folder)`): every such window shares that label, so its alias belongs
to that one window instead. It lasts only while the window stays open and
is never saved to `label_aliases.ini`, since there's nothing to recognize
the window by after it closes or the app restarts. Opening a folder in that
window switches it over to the folder's own alias, if any.

### Project list HUD favourites and recent folders

Clicking the fixed "+" square at the end of the project list HUD opens a
menu. **Start VS Code** opens a brand-new, empty VS Code window -- with
[assistant profiles](#assistant-profiles) configured it's a
submenu of which profile to open it as. **Start CLI** sits beside it and
does the same for a terminal CLI session, with each account expanding once
more to the working directory to start it in -- see [AI CLI
launches](#ai-cli-launches). Below them, past a divider, is
**Recent** (see below), then past another divider a
**Favourites** submenu: your saved favourite projects/folders
sorted by name, one submenu per favourite -- hover a favourite's name to expand it to
**Open in VS Code as Last** / **Open in CLI as Last** (one click,
straight back to how the folder was open last -- a window or a CLI session,
on the account shown as the item's icon; see below), **Open in
VS Code As** (a submenu of the assistant profiles to open it as;
on an open folder it just brings its window forward, whatever profile that
runs), **Open in CLI** (a terminal CLI session in that folder -- see
[AI CLI launches](#ai-cli-launches)), **Copy Directory Path** / **Open Directory in File Explorer** (as
on a HUD item), **Set Alias...** / **Clear Alias** (the same
[aliases](#project-list-hud-aliases) as on a HUD item, so a favourite can be
renamed without opening it -- the edit box appears just above the "+"
button) and **Remove from Favourites**.

To add a favourite, right-click any regular item (or its border label
chip) and choose **Add to Favourites** -- this saves the window's currently
open folder (resolved to a real absolute path, with the same caveats as the
rest of the [item context menu](#project-list-hud-item-context-menu) above).
Once that folder is a favourite, the same item's menu offers **Remove from
Favourites** in its place. That only reaches a favourite while its window is
open, though -- the "+" button's own menu is the way to remove one that
isn't. A favourite is the folder, matched by its path (not label text),
whatever [assistant profile](#assistant-profiles) its window runs: the star shows
for it in any profile, and it stores no profile -- **Open in VS Code As**
picks one each time.

**...as Last** is the shortcut for the usual case: one click puts the
project back the way it was open last -- the same account, and the same one
of the two ways the hub can open it. The account shows as the item's icon,
and the item's text says which way it opens: **Open in VS Code as Last**
for a VS Code window, **Open in CLI as Last** for a terminal [CLI
session](#ai-cli-launches).

Two records answer that, each for the half it knows:

- **Whether it was a CLI session**, and the account it ran as, can only come
  from this app's own launch record (`recents.ini`), since VS Code knows
  nothing about a CLI session. So when the app's last launch in that folder
  was a CLI session, that is what the item offers.
- **Otherwise it is a window**, and the account comes from VS Code's own
  `profileAssociations` (in `storage.json`, the same association the app
  reads to tell an externally-opened window's account), because that is the
  account a window will actually open with. That is also why the item is
  right for folders opened before the app was running, or by VS Code itself.
  Where VS Code has no association at all -- which is every folder that has
  only ever had a CLI session in it, since VS Code records nothing until a
  VS Code *window* opens a folder -- the app's launch record answers for the
  account too.

The item is absent when neither knows: a folder VS Code never opened and
this app never launched, one last opened on the default profile, or one on a
VS Code profile no configured account claims (or one that is [switched
off](#assistant-profiles)). A window opened from here pins the folder to
that account's VS Code profile again, as any **Open in VS Code As** does.
Only launches the hub itself made are in `recents.ini`, so a project you
last opened by hand -- from VS Code's own Recent list, or a shortcut --
offers a window, which is what VS Code's association then says. A favourite's alias is keyed by the label its window
showed when last seen open (for a git repo that includes the branch), so it
applies again as long as the folder opens to the same label. Favourites are
stored in `favourites.ini` next to `config.ini`. Favourites are never opened automatically.

The **Recent** submenu lists the last 10 folders opened (`recent_folder_count`
in `config.ini`, 1-50), most recent first, whether they're open right now or a
favourite or not; folders that no longer exist are left out. Two sources are merged into that one list:

- **Folders VS Code opened** (stable and Insiders together), from VS Code's
  own records (`workspaceStorage`) -- so it also covers folders opened
  before the app was running, or by VS Code itself.
- **Folders the hub launched**, from `recents.ini` next to `config.ini` (the
  last 20, or `recent_folder_count` when that is higher, rewritten on every
  launch, each with the account it was launched as and whether it was a window
  or a CLI session). This is what makes an [AI CLI
  launch](#ai-cli-launches) count: VS Code only records a folder once a VS
  Code *window* has it open, so a folder you only ever opened a CLI session
  in would otherwise never appear here. Both launch paths are recorded the
  same way, so **Open in CLI** and **Open in VS Code As** both put
  their folder at the top of this list.

A folder in both sources appears once, at whichever of the two times is
newer. Each one has the same
submenu as a favourite, with **Add to Favourites** when it isn't one yet.
Its name and alias follow the same label a window with that folder open
would show -- for a git checkout, the repo and the branch it's on now.

### AI CLI launches

Besides opening VS Code windows, the hub can start an AI coding assistant as
a **terminal CLI session**, on the same [assistant
profiles](#assistant-profiles) the window launches use:

- **Start CLI**, in the "+" button's menu next to **Start VS Code**,
  starts a session with no project. Having no project, it has no folder to
  run in either, so each account expands to that choice: **Use User Profile
  as Working Directory** (your user profile folder, which this launch has
  always used) or **Select Working Directory...**, which opens the shell's
  folder picker and starts the session in the folder you pick.
- **Open in CLI**, on a HUD item's right-click menu and on each
  favourite/recent project in the "+" button's menu, starts one in that
  project's folder.

Both are submenus of which account to run as, in profile slot order, with
the same names and icons as the window launches -- **Start CLI** one
level further, as above. The account is what picks
the CLI: a Claude account runs Claude Code's `claude` pointed at that
account's folder via `CLAUDE_CONFIG_DIR`, a Codex account runs `codex`
pointed at its folder via `CODEX_HOME`. So two accounts' sessions stay
signed in as different accounts in the same way two VS Code windows do.

**Whether the CLI is actually installed isn't this app's business.** Every
configured Claude or Codex account is listed, and a CLI that can't be found
is run by its bare command name, so the terminal answers for itself:

```
'codex' is not recognized as an internal or external command,
operable program or batch file.
```

The window stays open on that message (`cmd /k`), which is the same thing
you'd see typing the command yourself -- better than an account quietly
missing from a menu with no way to tell why. The executable is looked for on
`PATH` first, then where its own installer puts it (`%USERPROFILE%\.local\bin\`,
`%APPDATA%\npm\`); a log line records when it fell back to the bare name.

With no Claude or Codex account configured, both entries appear as plain
items that run the first provider's CLI without pointing it at any account
folder, i.e. signed in as whatever your own environment already selects --
the counterpart to **Start VS Code** opening a window without an assistant.

Adding another provider later (Copilot, say) is one row in `AiClis()` in
`src/ai_cli.cpp` -- command name, executable names, installer paths. The
menus, the account handling and the terminal hosting are provider-neutral,
and `ProfileEnvironmentAssignment` already supplies whichever variable
points that provider at an account folder.

The session runs in Windows Terminal when it's installed, otherwise in a
plain console window; `ai_cli_terminal` forces one or the other. The window
is hosted by `cmd` with `/k`, so it stays after the CLI exits and its last
output (an error, say) is still on screen.

The account variable is set *inside* the command line (`set
CLAUDE_CONFIG_DIR=...`) rather than passed as a process environment, because
`wt.exe` is only a stub: when a Windows Terminal is already running it hands
the request over and *that* process spawns the shell, with its own
environment. An environment block would therefore have reached the session
only when no Windows Terminal happened to be running -- the account would
have been silently wrong about half the time. One consequence: a folder or
account path containing a `;` can't go through `wt.exe` at all (it reads `;`
as a tab separator, with no escape that survives the handoff), so those
launches fall back to a console window, with a log line saying so.

#### Tracked CLI terminals

A terminal started this way is tracked like a VS Code window: it gets its
own colored border, its own hub item -- with the account's profile badge and
the folder's AI status dot -- and its item's right-click menu, the same one a
VS Code item has. Turn that off with `ai_cli_track_terminals=false` and a
launch goes back to being a launch and nothing more. Usage rings stay
per-account, so a CLI session doesn't add one.

Only terminals this app launched are ever adopted. A terminal you started
yourself is left alone: the app would be guessing at its account and its
folder, which are exactly what the profile badge, the border color and the
folder-matched AI status must not guess at.

The window is recognized by the title the launch gives it (`<account> -
<folder>`, set with `wt --title` and, under the console host, with cmd's own
`title` command), with the process it was started from as a fallback. Claude
Code retitles its terminal with whatever it's working on; that's ignored
once the window is tracked, so the item's label, alias and place in the hub
don't move while it works.

The title is only a reliable name for the window until the CLI replaces it,
and a window can spend that whole time hidden: with Windows Terminal as
Windows' default terminal app, a launch forced to the console host
(`ai_cli_terminal=cmd`) gets a window that is created, titled by cmd,
retitled by the CLI, and only then shown -- by which point neither the title
nor the process would still identify it, since the window belongs to a
Windows Terminal that was already running. So a window is matched to its
launch as soon as it stirs, hidden or not, and that claim is held until the
window is actually shown and gets its border and item. Two consequences
worth knowing:

- An item stands for a *window*, not for a session. That only matters with
  Windows Terminal set to reuse an existing window (`windowingBehavior`),
  where the session opens as a tab in a window that's already there: the
  window as a whole is then what gets the border and the item, under this
  session's label, because a window's title is its active tab's. Its other
  tabs are along for the ride, and closing the session's tab leaves the item
  until the window itself closes. If the reused window isn't recognized at
  all, the launch simply gets no item, and the log says so 60 seconds later.
- A terminal item carries the same label as the VS Code window on the same
  folder, told apart by a `❯` prompt marker in front of it. They share that
  label's alias and drag-order slot too (see
  [aliases](#project-list-hud-aliases)), so renaming the project renames
  both, and the hub keeps the two items next to each other.

Its menu has **Open in VS Code As** where a window item has **Reopen
As**: a CLI session is started, not reopened, so instead of closing and
reopening anything, that submenu opens the terminal's folder in VS Code as
whichever account you pick, with the terminal left running beside it. Along
with **Open in CLI**, which starts another session the same way, a
project the hub only ever opened a CLI session in can be opened either way
from its own item. **Close Window** sends the terminal the same close
request its own X button does. The tray's **Close All Windows** and
**Restart All Windows** don't touch CLI terminals: "all windows" there means
VS Code.

### AI status indicator

Each HUD item can show a small status indicator in its top-right corner
for the AI coding assistant running in that VS Code window -- Claude Code
or Codex, whichever [assistant profile](#assistant-profiles) that window
runs:

![Two HUD items each showing a small green "waiting" status square in their top-right corner](assets/ai-indicator.png)

- **Working** -- amber, a small square chasing itself around an 8-position
  ring -- actively generating a response or running a tool (from
  `UserPromptSubmit` until the turn's `Stop`/`StopFailure`/`SubagentStop`).
- **Attention** -- red, a single pulsing square -- blocked mid-turn on a
  permission prompt or an MCP server asking the user something. This is
  the state that most needs you to look at it.
- **Waiting** -- green, a single static square -- the turn has finished
  and no background work is left, ready for your next prompt.
- No indicator at all if nothing's running there.

A window whose account this app knows only ever shows that assistant's own
sessions, and a window running no assistant shows nothing: both providers
match sessions to windows by folder, so without that a Codex window would
light up for the Claude session running on the same folder in another
window. A window whose account couldn't be determined (one opened outside
this app) still takes whichever provider reported its folder.

The rest of this section is about Claude Code; for Codex, which needs
nothing set up and reports fewer states, see [Codex status](#codex-status)
below and [docs/CODEX-AI-STATUS.md](docs/CODEX-AI-STATUS.md).

The indicator always follows what Claude Code itself tracks for the session
-- see [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#ai-status-follow-claude-code-background-work-included),
which also keeps the history of how that rule has changed and why.

Background work still running when a turn ends (a command running in the
background, whether Claude started it or you sent it there with Ctrl+B, or
a background subagent) keeps the indicator on **Working** until that work
ends, however it ends. That's the same work the Claude Code CLI lists in
its footer and `/tasks`; the VS Code extension's panel just doesn't show it.
Not counted: Claude Code's own live-update watchers and housekeeping tasks,
teammates, and pending `ScheduleWakeup`s / `/loop`s, since nothing is
running until one fires. A command left hung in the background keeps the
indicator on Working until you stop it. The background tasks listed at each
`Stop` are logged in `<data>\logs\claude_hook_events.log`, each marked
`counted` or `ignored`.

**Attention** can go stale on its own: there's no "permission granted, resuming" hook (unlike MCP
elicitation, which has `ElicitationResult`), so once a permission prompt
fires, nothing updates the status again until the turn's eventual `Stop` --
even if you answered it seconds later and Claude went right back to work.
Rather than guess with a timeout (any guess is wrong either for a prompt
you haven't actually answered yet, or for one you have), `claude_provider.cpp`
cross-checks against real evidence: Claude Code writes a transcript file per
session under `~/.claude/projects/<encoded-cwd>/<session_id>.jsonl`, gaining
a new line for every message and tool call regardless of which hooks are
wired up. If that file has been written to more than 10 seconds after the
status file's last hook-reported snapshot, that's independent proof
something happened more recently than what the hooks told us -- so the
status is corrected to "Working" instead of staying on a stale "Attention"
(or "Waiting"). Confirmed against a real stuck case: a `PermissionRequest`
fired and froze the status on "Attention" while the transcript kept growing
for another 14 minutes until the turn's `Stop` finally arrived -- this check
catches exactly that gap. Degrades harmlessly if the transcript file can't
be found (e.g. a future Claude Code version changes this layout) -- the
status just stays as last reported by the hooks, same as before this
existed.

That activity check turned out to be too loose in one direction and too
short-lived in the other, so a permission prompt now uses something exact
instead. The `PermissionRequest` hook records which tool call is blocked
(`pending_tool=<tool_use_id>`). The payload doesn't say -- the hook docs show a
`tool_use_id` on `PermissionRequest`, but Claude Code 2.1.270 doesn't send one
(confirmed from a captured real payload and from its bundled source) -- so the
hook finds it in the transcript, where the call's `tool_use` block is already
written: the unanswered call with that `tool_name` whose input equals the
payload's `tool_input`, or failing that the first unanswered one in the newest
assistant message. The hook log line says which (`toolUseId=... (via
exact-input)`), or `(unresolved)` if neither found it, in which case the looser
activity check below still applies. The answer to that prompt always lands in
the transcript as that same call's `tool_result` -- the approved tool's
output, your `AskUserQuestion` answers, or the rejection. Checked across 131
real transcripts: every one of 15,043 occurrences of `"tool_use_id":"<id>"`
was that call's own result. So "Attention" clears the moment that line
appears, with no timing window to expire (a session that answers a prompt and
then writes one long response can go ten minutes without touching its
transcript, which the 30-second activity window read as "back to
Attention"), and unrelated writes while the prompt is still open -- a
parallel tool's result, a title update -- no longer clear it early. A
subagent's prompt is watched in the subagent's own transcript
(`<session>/subagents/agent-<id>.jsonl`), where its result is written.

The hook also records Claude Code's own `transcript_path` for every event
rather than leaving the app to derive it from `cwd`. `cwd` follows the
session's shell, so once Claude `cd`s into a subfolder the derived path
names a transcript directory that doesn't exist -- which is how a session
sat on a pulsing "Attention" for over half an hour after its question had
been answered: its status file said `cwd=...\proplyst\src\web\app\src`, and
every transcript check silently found nothing.

**Working** has the opposite gap: `Stop` does not fire when the user
manually interrupts a turn (Escape/Ctrl+C mid-response), confirmed against
a real session that stayed reported as "Working" for over 20 minutes after
being interrupted, with no hook ever firing again. Rather than another
timeout, this uses an even more direct piece of evidence: Claude Code
appends a literal `[Request interrupted by user]` marker to the transcript
the moment an interrupt happens. If a session's status is "Working" and the
transcript's last message is that exact marker (meaning nothing has
happened since), it's corrected to "Waiting" -- an interrupted turn is over,
same as a normal one. Lines that aren't messages are skipped, since
renaming the session after the interrupt appends title lines after the
marker.

The transcript directory name is derived from the project's absolute path:
every non-alphanumeric character (`:`, `\`, `.`, a space, an already-literal
`-`, etc.) becomes its own `-`, not collapsed -- confirmed against real
directories on disk, including a worktree path with a literal `.` in it
(`...\repo.worktrees\...` became `...-repo-worktrees-...`, the `.` isn't
special-cased).

If a window has more than one session running (e.g. several terminals),
the indicator reflects the aggregate, in that priority order: Attention
beats Working beats Waiting.

Controlled by `config.ini`:

```ini
ai_indicator_enabled=true           ; turn the whole feature on/off
ai_indicator_provider=claude,codex  ; comma-separated; "copilot" reserved for later
ai_indicator_color_working=FF9F0A
ai_indicator_color_attention=DC2626
ai_indicator_color_waiting=34C759
ai_indicator_border_color=auto ; "auto" (black/white by contrast) or a fixed hex RRGGBB
```

Claude Code has no built-in way for another app to observe its state, so
this works via Claude Code's **hooks**: `claude_status_hook.ps1` (repo
root, shipped in the app folder) runs on several of Claude Code's
lifecycle events and writes a small status file per session under
`<data>\claude_status\`. This app manages the hook registrations in every
[assistant profile](#assistant-profiles)'s `settings.json` (the default one is
`%USERPROFILE%\.claude\settings.json`) for you -- automatically, on
startup and every **Reload Config** -- adding them when
`ai_indicator_enabled=true` and `claude` is in `ai_indicator_provider`,
removing them otherwise. No manual JSON editing needed. It only ever
touches its own entries (recognised by the hook script's name, so a
relocated install's old ones are found and replaced too) -- everything else
in that file, including hooks you've
added yourself, is left alone. If it can't safely parse that file (e.g. a
hand-edit broke its JSON), it logs a warning, sets the tray icon's warning
badge, and leaves the file untouched rather than risk overwriting it -- see
`src/claude_provider.*` and `src/json_scan.*`.

This is Claude Code's implementation of a generic `AiProvider` interface
(`src/ai_provider.h`) -- installing/removing whatever config it needs and
reading back whatever it reported are the two things any AI assistant
integration has to do, so each one plugs in behind the same interface
without changing anything else that uses it (`tracking.cpp`'s
window-matching). Codex's implementation is the same interface with an
empty install step (`src/codex_provider.*`), and a future Copilot one would
be too.

A hook here applies to every Claude Code session on the machine, in any
project -- not just this repo. Changes to a profile's `settings.json` are
picked up by already-running sessions automatically (typically within a
few seconds), so nothing needs restarting for it to take effect. Each
status file is matched to a tracked window by folder (a real absolute-path
match when VS Code has recorded one, e.g. via `workspaceStorage`, falling
back to a plain name comparison otherwise -- see `src/claude_provider.*`
and `src/worktree_resolver.*`). A window with no folder open (`(no folder)`)
takes the sessions whose cwd is exactly your home directory, which is where
Claude Code starts in such a window. If several no-folder windows are open
they all show the same status, because nothing in a session says which of them
it runs in. Stale/abandoned status files are cleaned
up automatically -- see "Known limitations" below for exactly how.

Every [assistant profile](#assistant-profiles) gets the hooks, in its own
`settings.json`, all running the one script in the app folder, so every profile's
sessions report to the same `claude_status\` folder (each status file notes
its profile's folder as `config_dir=`). Sessions match windows by folder
alone, whatever profile they run as: VS Code keeps one window per folder.
Turning the indicator off removes the hooks from every profile, and so does
dropping a profile from `config.ini` (the settings files hooks were put in
are listed in `<data>\claude_hooks_installed.ini`). Hook entries this app wrote
from anywhere else -- an older install location, or a profile folder copied
from another Windows account -- are recognised by their script name and
replaced.

#### Codex status

Codex needs nothing installed, configured or trusted: this app reads the
files Codex already writes for itself under each Codex profile's folder
(`CODEX_HOME`, `%USERPROFILE%\.codex` by default). Nothing in Codex's own
configuration is ever written to.

- A thread is **live** while its lock file exists in
  `<CODEX_HOME>\thread-writer-locks\`; Codex removes that file when the
  thread closes, so a window whose Codex panel is gone shows nothing.
- Its state comes from the newest turn boundary in that thread's session
  rollout (`<CODEX_HOME>\sessions\<year>\<month>\<day>\rollout-*.jsonl`):
  `task_started` means **Working**, `task_complete` or `turn_aborted`
  (an interrupted turn) means **Waiting**.
- **Attention** is not reported. Codex does not record a prompt it is
  blocked on in the rollout, so an approval prompt looks like a turn that
  is still working. Codex's own hook engine would report it, but a hook has
  to be trusted inside Codex by hand before it runs at all -- see
  [docs/CODEX-AI-STATUS.md](docs/CODEX-AI-STATUS.md) for both, with the
  evidence behind the rules above.
- A turn whose rollout has been silent for over 10 minutes is reported as
  Waiting: a running turn appends to its rollout constantly, and a real
  local rollout ends mid-turn with its `task_started` never closed.
- A subagent's own session is not reported separately -- it runs inside its
  parent's turn, which already shows as Working.

Rollouts are append-only, so after the first read of one only the bytes
added since are scanned, rather than the tail of a multi-megabyte file on
every hub sync (`src/codex_provider.*`).

### Assistant profiles

A profile is one Claude or Codex account folder. Configure up to ten in
`config.ini`; both launch menus and usage rings follow slot order.
The **Start VS Code**, **Open in VS Code As**, and **Reopen As** menus
show only configured accounts, using their profile names without added
provider prefixes. Reopen As works for empty windows too. With no accounts
configured, ordinary start/open actions launch a window without an assistant.
The same accounts drive **Start CLI** / **Open in CLI**, which list
every Claude and Codex account whether or not its CLI is installed -- see
[AI CLI launches](#ai-cli-launches).

```ini
profile_1_type=Claude
profile_1_name=Claude Personal
profile_1_profile_path=%USERPROFILE%\.claude
profile_1_icon=
profile_1_color=
profile_1_enabled=true
profile_1_ring_badge=true
profile_1_usage_enabled=true
profile_1_vscode_profile=Claude Personal

profile_2_type=Codex
profile_2_name=Codex Personal
profile_2_profile_path=%USERPROFILE%\.codex
profile_2_icon=
profile_2_color=172B36
profile_2_ring_badge=true
profile_2_usage_enabled=true
profile_2_vscode_profile=Codex Personal
```

- **Type and path:** type is case-insensitive. `None`, an empty type, or an
  empty path means no assistant. An unknown type or invalid path warns and
  cannot select another account. Standard accounts require explicit paths
  such as `%USERPROFILE%\.claude` and `%USERPROFILE%\.codex`. Paths accept
  environment expansion and UNC folders. Duplicate accounts are matched by
  provider and normalized path; slot/name changes do not change identity.
- **Launching:** Claude sets `CLAUDE_CONFIG_DIR`, Codex sets `CODEX_HOME`,
  and None sets neither. Both environment variables are explicitly set,
  clearing the unselected one so an inherited account cannot choose the
  window's assistant. Which assistant extension a window has is left to its
  VS Code profile, which installs only that account's: no launch passes
  `--disable-extension`, because the flag landed on the VS Code *process*
  whenever the launch was what started VS Code, and then applied to every
  window of that session -- any window that reloaded came back with the
  extension "disabled by the environment", whatever account it ran. The
  selected assistant must be installed and enabled in the VS Code profile.
  Terminal CLI commands remain available. The environment only holds for the
  window being opened -- see
  [One assistant per window](#one-assistant-per-window).
- **VS Code profile:** `_vscode_profile` names a VS Code profile to open this
  account's windows with (`code --profile`), which is the only setting that
  keeps the account in place afterwards. A name VS Code doesn't have is
  ignored with a warning, since opening with it would create an empty
  profile.
- **Changing windows:** Reopen As closes the old window normally, then opens
  its folder under the selected profile. VS Code still prompts for unsaved
  changes; cancelling the close cancels reopening. Opening an already-open
  project from Recent/Favourites activates it without changing its account.
- **Names and icons:** `_name` defaults to the account email, then its folder
  name. `_icon` accepts an image path relative to `config.ini` or an absolute
  path, bare base64, or a data URI. Nonstandard account folders fall back to
  a letter badge; standard provider folders show an icon only when one is
  supplied. `_ring_badge=false` hides only the icon beside the usage rings.
  `_color` is an optional RRGGBB background for that account's rings.
- **Switching an account off:** `_enabled=false` keeps the account's lines in
  `config.ini` but takes it out of use, for when you want it back later
  without retyping it. It disappears from everywhere a launch starts
  (**Start VS Code**, **Start CLI**, **Open in VS Code As** and **as
  Last**, **Reopen As**), shows no usage ring, and nothing of it is polled:
  no usage is fetched, no hooks are installed in its folder (any already
  there come out on the next sync), and its own CLI sessions stop driving
  the [AI status indicator](#ai-status-indicator). A window that is already
  open on it keeps its name, icon and badge, so nothing on screen changes --
  switching an account off does not disown its windows. Empty means true,
  as for the other account toggles. Use **Reload Config** after changing it.
- **Usage:** `_usage_enabled=false` hides an account's rings while keeping it
  available for launching. `usage_meter_enabled` and
  `usage_meter_refresh_minutes` apply to both providers. None has no rings.
- **Window identity:** app-managed selections, including None and empty
  windows, are saved in `window_profiles.ini` with window/process identity
  and restored when vscode-border restarts. A closed window is forgotten.
  Without an app launch record, the folder's VS Code profile decides, when
  it maps to a configured account (`_vscode_profile`); failing that, Claude
  IDE lock files provide best-effort folder matching. A window with neither
  is left on no account unless `default_profile` names one to fall back to
  (below); the app never assumes the first configured profile. Restart All
  warns about windows whose folder or selected account cannot be recovered.
- **Fallback account:** `default_profile` (a top-level key, not a
  `profile_<N>_` one) names the account to read a window as when none of the
  evidence above speaks -- so every VS Code window matches a configured
  account instead of showing none. It takes the CLI's selector form
  (`_key`, `_name` or `slot:<N>`), is resolved on use so **Reload Config**
  applies it, and is refused -- with one warning -- for an account that is
  missing or switched off. Evidence always wins over it: a window it
  covered that later grows an IDE lock, or whose folder is associated with
  another account, is corrected and the change is logged. The app also puts
  that account's VS Code profile into VS Code's own `window.newWindowProfile`,
  so VS Code decides the same case the same way -- see [Folders VS Code pins
  to the wrong profile](#folders-vs-code-pins-to-the-wrong-profile).

#### One assistant per window

The environment a launch passes does not survive on its own. A window VS Code
opens by itself (**File > Open Folder**, a worktree picker, **New Window**)
gets the VS Code process's environment, not the one this app passed for the
window it was opened from, so `CLAUDE_CONFIG_DIR` falls back to whatever the
user account sets. Such a window can therefore run a different account than
the window it came from -- including the one whose terminal you then type
`claude` in.

Disabling the other assistant's extension per launch is no help either, and
this app does not do it. VS Code's `--disable-extension` is, in its own help,
"not persisted and ... effective only when the command opens a new window",
so it is gone as soon as the window reloads -- which opening a folder in it
does -- and when the launch is what *starts* VS Code the flag lands on the
process instead, where it disables that extension in every window of the
session.

A VS Code profile does survive both: it carries its own enabled extensions
and its own settings, and VS Code hands it to windows it opens itself. So to
pin one assistant to a window, give each account a VS Code profile
(`_vscode_profile`) and set up that profile once in VS Code:

- Enable only that account's assistant extension in it, and mark the
  extensions that have nothing to do with either "Apply to all profiles" so
  they stay available everywhere.
- Put the account folders in the profile's own settings, pointing the other
  assistant's variable at an empty folder so its CLI finds no login rather
  than silently using the account configured in another slot:

```jsonc
// settings for the VS Code profile of a Codex account
"terminal.integrated.env.windows": {
  "CODEX_HOME": "C:\\Users\\you\\.codex",
  "CLAUDE_CONFIG_DIR": "C:\\Users\\you\\.no-claude"
}
```

VS Code remembers which profile each folder was last opened with, which is
part of what lets this app recognize a window it did not open: for such a
window the account is the one whose live Claude IDE lock names the folder --
Claude Code's own record of the account folder it runs out of there -- and
the folder's VS Code profile when no lock names it, or when the folder is
associated with a Codex account.

That record holds one profile per folder, so the same folder cannot be open
under two accounts at once: opening it as the second account re-points the
folder, and the next window VS Code opens for it by itself gets that
profile's extensions and terminal environment. The app warns when a
window's folder is pinned to an account other than the one the window is
running, and **Reopen As** pins it back.

#### Folders VS Code pins to the wrong profile

A folder can end up pinned to an account you never opened it as. VS Code
chooses a new window's profile in this order (VS Code 1.144, `mainImpl.js`):

1. the folder's own association, if it has one;
2. the setting `window.newWindowProfile`, if it names a profile;
3. **the profile of the last active window**;
4. the Default profile.

It then writes the result back as the folder's association, whichever step
produced it. So opening a folder VS Code has never seen -- from Explorer's
**Open with Code**, a shortcut, or `code .` -- while a work window happens
to be the last active one pins that folder to the work account, for good,
without asking. (A window this app opens is immune: it passes
`code --profile`, which wins over all four steps.)

One key stops it, `default_profile` in `config.ini`:

```ini
default_profile=van1
```

It names the account this app reads a window as when nothing identifies it
(see [Assistant profiles](#assistant-profiles)), **and** the app writes that
account's VS Code profile (`profile_<N>_vscode_profile`) into VS Code's own
`window.newWindowProfile` -- on startup and on **Reload Config**, in both
stable's and Insiders' `settings.json`:

```jsonc
// %APPDATA%\Code\User\settings.json, written by this app
"window.newWindowProfile": "van1"
```

That setting is VS Code's own step 3 above: an unassociated folder opens on
that profile instead of "whatever window was last active". It is an
application setting, so it lives in the Default profile's `settings.json`
and applies everywhere, and folders that already have an association are not
affected.

The setting is managed the same way `window.title` is (see [Getting the
repo/branch label](#getting-the-repobranch-label-instead-of-just-the-folder-name)):
whatever it held before is remembered in `window_title_state.ini` and put
back when `default_profile` is cleared -- unless something else changed it
in the meantime, in which case the app leaves it alone and gives up
ownership. Changing `default_profile` to another account just rewrites it.
Nothing is written when `default_profile` is empty, when its account names
no VS Code profile, or when VS Code has no profile by that name (that would
make VS Code create an empty one); the last case is logged as a warning.

A folder already pinned to the wrong account is re-pinned by opening it
once as the right one: **Reopen As** on its window, **Open in VS Code As**
from the "+" menu, or `vscb open <folder> --profile <handle>`.

**Existing configurations migrate automatically.** When only old
`claude_profile_<N>_*` / `codex_profile_<N>_*` keys are present, the app
backs up the original config as `config.ini.pre-unified-profiles.*.bak`
and writes shared slots with explicit account paths. Names, icons, colors,
badge visibility and Codex usage enablement are retained, with Claude
accounts first and Codex accounts next. Unrelated settings and comments are
kept. A file containing new `profile_<N>_*` keys uses the new rules and never
reactivates an old default account. Credentials and favourites are not moved.

Claude Code keeps `.claude.json` inside the selected folder whenever
`CLAUDE_CONFIG_DIR` is set. If the default account's state exists only at
`%USERPROFILE%\.claude.json`, copy it to
`%USERPROFILE%\.claude\.claude.json` before opening windows as that account.
The app warns if this setup is incomplete.

## The CLI: `vscb.exe`

`vscb.exe`, in the [app folder](#deployment) next to `vscode_border.exe`, lets
another program drive the app: ask which assistant
accounts are configured and what each is for, then have a working directory
opened as one of them.

```powershell
vscb profiles list
vscb open D:\Src\thing --profile work --mode window --alias "Task 42"
vscb alias set D:\Src\thing "Task 42"
```

`vscb describe --json` returns the commands, the field meanings, the exit codes
and the accounts in one document -- enough for a program (or an agent picking an
account for a task) that has never seen this CLI.

Three `config.ini` keys per account slot exist only for this, and change nothing
about how the app behaves:

```ini
profile_1_key=work
profile_1_purpose=Work repos: company org access, internal packages
profile_1_tags=work,repos,private
```

`_key` is the short handle `--profile` takes (an account without one answers to
`slot:<n>`). `_purpose` and `_tags` are free text the app only reports, and the
only thing that says what an account is for.

It can also name what it opens. `--alias` on `open`, and the `alias
set`/`clear`/`list` commands, write the same per-project alias the hub's own
right-click > **Set Alias** writes (see [Project list HUD
aliases](#project-list-hud-aliases)) -- filed under the project's label, so it
covers the VS Code window and the AI CLI terminal on that folder together, and
the folder need not be open. A caller can therefore make the window it asked
for recognisable among a dozen others.

A launch made this way is the same launch the tray or hub menu makes: the app
performs it, so the window gets its border, its hub item and its account badge,
and counts towards **Recent**. Every command needs the app running; `vscb` exits
with code 3 when it isn't. An account that is switched off is refused, exactly as
the menus refuse it.

[docs/CLI.md](docs/CLI.md) is the integration guide: how to invoke it, the exit
codes, every command's exact JSON response, worked examples in PowerShell and
Python, the rules an integrator needs to know, and the design decisions behind
it all. `vscb describe --json` is the machine-readable form of the same thing.

### Claude usage rings

Each configured Claude account with usage enabled gets an outer weekly ring
and an inner session (5-hour) ring. They use the account's Claude Code login
and refresh every `usage_meter_refresh_minutes`. Colors are green, amber
from 70%, and red from 90%. Hover for exact usage, reset times, last update,
and any failure. Unavailable usage replaces the numbers with a pulsing
amber `!`; a network failure warns only after it survives another refresh.

![Usage rings with normal and unavailable readings](assets/usage-rings.png)

The reader calls `https://api.anthropic.com/api/oauth/usage` with the
account's own `.credentials.json`. That endpoint is undocumented. The app
never rotates Claude's refresh token itself. An expired login is renewed
by running Claude Code briefly under the selected account with no model
input. The implementation and earlier design decisions are described in
[docs/USAGE-RINGS.md](docs/USAGE-RINGS.md).

### Codex usage rings

A configured `profile_<N>_type=Codex` account with a nonempty path and usage
enabled gets the same twin-ring presentation. The inner ring is Codex's
primary limit; the outer is its secondary limit, usually session and weekly.
The tooltip matches Claude's Session/Weekly labels, local times and readable
countdowns such as `3h 37m` or `6d 22h`. Unusual window durations reported
by Codex are shown explicitly. Missing windows remain unknown.
Unavailable/error states match Claude's rings.

Sign into each folder with **ChatGPT**, using Codex's normal login flow.
For a second account, create its folder, set `CODEX_HOME` to that folder
in a separate terminal, then run `codex login`. API-key logins do not expose
ChatGPT usage limits. These folders are separate from Codex's configuration
presets, which do not select separate account logins.

The app finds native `codex.exe` on PATH, in standard standalone install
locations, or in the stable/Insiders Codex VS Code extension. Each refresh
runs a short-lived hidden `codex app-server` with the selected home folder,
calls `account/read` and `account/rateLimits/read`, then closes it. No model
turn is started. Codex manages its login and token renewal; this app never
reads its tokens or logs raw account responses. A changed `auth.json`
prompts an early retry after a failed read.

No companion extension is needed for usage rings. References:
[Codex account API](https://learn.chatgpt.com/docs/app-server#auth-endpoints),
[CODEX_HOME](https://learn.chatgpt.com/docs/config-file/environment-variables).

Config, migration, profile environments, window assignments, usage parsing,
worker lifecycle and ring ordering are checked by
`powershell -ExecutionPolicy Bypass -File tests/run.ps1` without a login or
network. The runner creates a temporary build directory and removes it on
completion, including after a failed check. The one-time desktop probe
scripts were removed after verification. See
[the refactoring contract and verification record](docs/UNIFIED-PROFILES.md).

### Project list HUD position/size memory

Ctrl+left-click-dragging the project list HUD to slide or resize it is
remembered separately per **monitor scenario** -- the current set of active
monitors, identified by hardware id (so unplugging/replugging or switching
a projector between "extend" and "second screen only" doesn't lose the
placement you set for each one). Sliding it while on a laptop's built-in
screen, then again after connecting an external monitor, remembers both
independently and switches between them automatically as monitors are
connected/disconnected -- no manual re-positioning needed each time. A
scenario that's never been manually placed falls back to the default:
the right end of the band, sized to fit the labels. Stored in
`project_list_hud_positions.ini` next to `config.ini`.

### Getting the repo/branch label instead of just the folder name

![Label chip showing repo/branch on one window and the folder name on another](assets/label.png)

The label is scraped from the VS Code window's title -- there's no other
way for an external app to ask VS Code what folder a window has open. By
default VS Code's title only contains the folder name, so to show the git
repo + branch instead, VS Code's `window.title` setting needs to be:

```json
"window.title": "${activeRepositoryName} - ${activeRepositoryBranchName} - ${folderName} - ${appName}"
```

**This is applied automatically -- no manual settings.json editing
needed.** Whenever `show_label=true` (the default), this app writes that
`window.title` value into VS Code's global `settings.json` for you (both
stable and Insiders, whichever are installed), the moment it starts or
Reload Config runs. If `window.title` already had some other value, the
original is remembered (in `window_title_state.ini` next to `config.ini`)
and restored automatically the next time you set `show_label=false` and
reload. If `window.title` wasn't set at all, it's removed again on
disable, leaving the file exactly as it was found.

If `window.title` already happened to have exactly that same value before
this app ever touched it (e.g. you'd set it manually per an older version
of this doc), it's left alone and not tracked for restoration -- turning
the label off later won't remove it. If you edit `window.title` yourself
while the label is on, that edit is respected: this app notices the value
no longer matches what it wrote and stops managing it rather than
overwriting your change.

With this set, the label shows `repo - branch` when the window is inside a
git repo, and falls back to just the folder name otherwise (e.g. a plain
folder with no `.git`, or an empty window). If you use git worktrees, VS
Code's `${activeRepositoryName}` shows the *worktree's* folder name rather
than the main repo's -- this app corrects that automatically as long as
your worktrees follow the `<mainRepo>.worktrees\<worktreeName>` layout, by
reading VS Code's own recently-opened-folder records. That mapping is
built once and cached in memory; use **Reload Config** from the tray icon
to pick up worktrees created after the app started.

## Known limitations

- Only tracks VS Code's own top-level windows (`Code.exe` / `Code -
  Insiders.exe` main editor windows, not floating panels/dialogs).
- If you have more open windows than colors in the palette, colors repeat.
- Border thickness/color is drawn by this app, not by Windows -- closing the
  app removes all borders immediately (nothing persists in the registry or
  window state).
- Deleting/uninstalling this app while `show_label=true` leaves the
  `window.title` edit it made in VS Code's `settings.json` in place --
  there's no uninstall hook to restore it. Set `show_label=false` and let
  it reload (or start it once more) before removing the app if you want
  that reverted first.
- If a terminal running Claude Code is killed abruptly (not a clean `/exit`
  or closing the terminal normally), its `SessionEnd` hook never fires --
  Claude Code's hook payload has no process id or other liveness signal in
  it at all, so there's no *documented* way to detect that. This app works
  around it anyway: `claude_status_hook.ps1` walks up its own process
  ancestry looking for the real `claude.exe` process and records that pid,
  and `claude_provider.cpp` does a live lookup of that pid (via
  `OpenProcess`/`QueryFullProcessImageNameW`, confirming it's *still*
  claude.exe and not some unrelated process Windows has since reused that
  pid for) every time it reads statuses -- a confirmed-dead session is
  deleted automatically, no manual cleanup needed in the normal case. This
  relies on undocumented internals (specifically, that Claude Code's hook
  processes are descended from the main `claude.exe` process a small,
  bounded number of hops up) that could change in a future Claude Code
  update. The walk has two backstops, since in practice it fails only on
  `SessionStart` -- where an intermediate shell has already exited, leaving
  no chain to follow, and where there is also no earlier pid on file. A
  resumed session carries its own id on `claude.exe`'s command line
  (`--resume=<session_id>`), which identifies the process unambiguously, so
  that is tried next; failing that, any pid already recorded for the
  session is carried forward rather than dropped. Neither helps a *fresh*
  session that dies immediately, and whichever way the lookup ends it
  records why in `<data>\logs\claude_hook_events.log` (`pidLookup=[...]`).
  If it does come up empty, that session's status is logged (`claude_provider: ... has no pid recorded`)
  and falls back to a much coarser, generous 24-hour staleness check
  instead (a status with no pid that hasn't been updated in over a day is
  treated as abandoned) -- deliberately not applied to the normal, precise
  pid-based path, since a genuinely long-running task can legitimately stay
  "working" for 30+ minutes and a short timeout would misfire on it there.
  Between the two, every case resolves on its own -- there's no manual
  clear/recovery action, by design, since one shouldn't be needed.
- Claude Code status matching falls back to a plain folder-name comparison
  when VS Code hasn't recorded that folder's real path (e.g. multi-root
  workspaces aren't covered) -- two windows opened on different folders
  that happen to share the same name are indistinguishable in that case.
- Codex windows never show **Attention**: Codex doesn't record a prompt it
  is blocked on in the session rollout this reads, so an approval prompt
  looks like a turn still working (see "Codex status" above). An
  interrupted turn, which Claude Code's hooks can't report either, *is*
  covered for Codex -- it writes `turn_aborted`.
- A Codex thread left behind by a crashed process (its lock file never
  removed) keeps showing Waiting until that file is gone. Closing the
  thread, or Codex starting again, clears it.
- Deleting/uninstalling this app while `ai_indicator_enabled=true` leaves
  the hook entries it added in each profile's `settings.json` in place -- same
  caveat as `window.title` above, no uninstall hook runs. Claude Code will
  keep harmlessly invoking a now-missing script path. Set
  `ai_indicator_enabled=false` and let it reload (or start it once more)
  before removing the app if you want those removed first.

## Project layout

- `src/vscode_border.cpp` -- tray icon and app lifecycle (`wWinMain`).
- `src/file_util.*` -- shared exe-relative path / file-read / file-write helpers.
- `src/text_util.*` -- shared UTF-8-safe line-escaping helpers for the small `*.ini` state files below.
- `src/monitor_scenario.*` -- identifies the current active-monitor set and persists/recalls the
  project list HUD's placement per scenario (see "Project list HUD position/size memory" above).
- `src/label_alias.*` -- persists/recalls user-set label aliases (see "Project list HUD aliases" above).
- `src/favourites.*` -- persists/recalls the "+" button's favourite projects list (see "Project list HUD
  favourites" above).
- `src/recents.*` -- persists/recalls the folders the hub itself launched, which the "+" button's
  **Recent** submenu merges with VS Code's own records (see "Project list HUD favourites and recent
  folders" above).
- `src/hub_items.*` -- persists/recalls what the hub remembers per project across restarts: its item
  order and the palette colour each project is on (see "Project list HUD ordering" above).
- `src/project_note.*` -- persists/recalls the free-text note kept per hub item (see
  [notes](#project-list-hud-notes) above), plus the note popover's remembered size.
- `src/note_editing.*` -- the editing behaviour added to a note's text box: finding `[ ]`/`[x]`
  markers, hit-testing a click on one, and the Enter/Ctrl+L/Tab shortcuts (see [note
  checklists](#note-checklists) above). Knows only about the text box, not the popover or the hub.
- `src/note_template.*`, `src/note_template_editor.*` -- reusable note bodies and the tray editor
  that manages them.
- `src/cli_protocol.*` -- the wire format `vscb.exe` and the app share: the request/reply framing, the
  per-user pipe name, and the JSON writer (see [the CLI](#the-cli-vscbexe) above).
- `src/cli_profiles.*` -- naming an assistant account from a command line, and the account listing in
  both renderings. Reads `g_config` and nothing else, which is what lets the test suite cover it.
- `src/cli_server.*` -- the named-pipe server other programs drive the app through: serves on a worker
  thread, runs each request on the UI thread.
- `src/cli/main.cpp` -- `vscb.exe` itself: parses a command line into one request, prints the reply,
  exits with the app's status code. Linked as its own console-subsystem exe.
- `src/ai_provider.h` -- abstract interface an AI coding assistant integration implements (install/remove its
  config, read back its reported status, manual clear) -- see "AI status indicator" above.
- `src/claude_provider.*` -- Claude Code's `AiProvider` implementation: installs/removes its hook
  registrations in every Claude profile's `settings.json`, reads the per-session status files
  `claude_status_hook.ps1` writes, and auto-expires ones whose recorded pid is no longer a live
  `claude.exe` process (see "Known limitations" above).
- `src/vscode_profiles.*` -- reads VS Code's own profile records (`storage.json`:
  `userDataProfiles`, `profileAssociations`) to tell which VS Code profile a folder was last
  opened with, and whether a configured `_vscode_profile` name exists (see "One assistant per
  window" above).
- `src/codex_provider.*` -- Codex's `AiProvider` implementation: installs nothing, and reads each
  Codex profile's live thread locks and session rollouts (see "Codex status" above and
  `docs/CODEX-AI-STATUS.md`).
- `src/assistant_profile.*`, `src/window_profile.cpp` -- shared account names, icons, launch environments,
  extension selection, Claude IDE-lock inference and durable window assignments.
- `src/profile_config.*` -- shared profile parsing, path normalization, IDs and backed-up legacy migration.
- `src/usage_rings.*` -- builds the ring display in profile slot order across providers.
- `src/claude_usage.*` -- Claude session/weekly usage per Claude profile for the hub's usage rings: fetching,
  renewing an expired login, and the tooltip text (see "Claude usage rings" above).
- `src/codex_usage.*`, `src/codex_usage_client.*`, `src/codex_usage_protocol.*` -- Codex profile usage rings,
  cancellable app-server queries, account-limit parsing and tooltips (see "Codex usage rings" above).
- `src/profile_icon.*` -- shared Claude/Codex profile image and letter-badge rendering.
- `src/json_scan.*` -- minimal JSONC span-scanner (find/insert/remove one key or array element without
  parsing/reserializing the rest of the file), generalized from `vscode_settings.cpp`'s scanner.
- `src/logger.*` -- file logging.
- `src/config.*` -- `config.ini` loading.
- `src/window_title.*` -- VS Code window title parsing (repo/branch/folder).
- `src/worktree_resolver.*` -- maps a git worktree's folder name back to its main repo name, and resolves a
  folder's real absolute path (used for the AI status indicator's window matching).
- `src/vscode_settings.*` -- auto-manages VS Code's `window.title` setting to match `show_label` (see [Getting the repo/branch label](#getting-the-repobranch-label-instead-of-just-the-folder-name)).
- `src/window_discovery.*` -- finding/filtering the top-level windows this app can track: VS Code windows, and
  terminal windows, which only count once `ai_terminal.*` recognizes one as a launch of its own.
- `src/overlay.*` -- passive per-window border overlay creation/painting.
- `src/project_list_hud.*` -- interactive desktop project-list HUD: sorts/sizes/positions itself from the entries it's given, plus hover focus, click, move, and resize behavior.
- `src/layered_rendering.*` -- shared alpha-blended text helpers for layered windows.
- `src/tray_icon.*` -- tray icon warning-badge compositing.
- `src/diagnostic_snapshot.*` -- tray menu's Capture Diagnostic Snapshot (screenshot + monitor/DPI/geometry report).
- `src/ai_cli.*` -- starts an assistant's terminal CLI on a given account and folder (see "AI CLI launches"
  above): the per-provider CLI table, locating the executable, choosing the terminal host, and carrying the
  account variable through the command line.
- `src/ai_terminal.*` -- matches a terminal window to the AI CLI launch that opened it, so tracking knows its
  account and folder (see [Tracked CLI terminals](#tracked-cli-terminals) above). Holds each launch until its
  window appears, and drops it if none does.
- `src/vscode_cli.*` -- locates VS Code's `code`/`code-insiders` CLI shim; opens new VS Code windows and closes all of them (shared by the hub and the tray menu).
- `src/vscode_installs.*` -- remembers VS Code's install from its windows (`vscode_installs.ini`), so a new
  window can be opened once none is open, without configuration.
- `src/tracking.*` -- tracked-window bookkeeping, WinEvent hooks, border sync, and feeding the HUD its entries.
- `assets/profile-icons/` -- the account icon sets, shipped in the app folder as `profile-icons/` and named by
  `profile_<N>_icon` with a relative path.
- `src/resource.rc`, `assets/app.ico`, `assets/square-dashed.png` -- tray icon resource (`app.ico` is generated from the PNG; see [Credits](#credits)).
- `config.ini` -- default config template (shipped as `config.default.ini`, which the app copies into its data
  folder the first time it starts).
- `claude_status_hook.ps1` -- Claude Code hook script (shipped in the app folder; see "Claude Code
  status dots" above).
- `build.cmd` / `install.cmd` / `uninstall.cmd` / `deploy.cmd` and `scripts/*.ps1` -- the four deployment scripts
  (see [Deployment](#deployment)).
- `tests/run.ps1` -- the regression suite; no login or network needed.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) -- design decisions and why.
- [docs/PERFORMANCE.md](docs/PERFORMANCE.md) -- measured resource usage and optimizations.
- [docs/INVESTIGATING-WARNINGS.md](docs/INVESTIGATING-WARNINGS.md) -- how to chase down a `[WARN]` line in the data folder's `logs\`.
- [docs/USAGE-RINGS.md](docs/USAGE-RINGS.md) -- the Claude usage rings' design decisions, with the archived
  mockup [docs/usage-rings-mockup.html](docs/usage-rings-mockup.html).

## Credits

Tray icon: ["Square dashed" icon](https://www.flaticon.com/free-icon/square-dashed_17295663) from Flaticon.
