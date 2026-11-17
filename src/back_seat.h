#pragma once

#include <string>

// back-seat: driving this machine's Claude Code sessions from a Telegram
// conversation (see back-seat\README.md).
//
// Two halves live here, and nothing else in the app needs to know about
// either:
//
//  - The hooks. back-seat reaches sessions through five of Claude Code's
//    lifecycle events, installed into every Claude profile's settings.json.
//    That is exactly the job claude_hook_install.h already does for the status
//    indicator, so this module only describes what it wants and lets that do
//    the work.
//
//  - The bridge. A small Node process owns the single Telegram long-poller and
//    serves the hooks over 127.0.0.1. It has to be running for any of this to
//    work, and it is not something the user should have to start: the app is
//    already here and already starts at logon, so it starts and supervises the
//    bridge as a child process in a job object, which also means the bridge
//    goes away with the app rather than being left behind polling Telegram.
//
// Enabled by back_seat_enabled in config.ini. While disabled, the hooks come
// out of every profile and no bridge runs.

// What the hub shows about back-seat. Deliberately coarse: the question a
// glance at the hub answers is "can I drive this from my phone right now".
enum class BackSeatState {
    Disabled, // back_seat_enabled = false
    Down,     // should be running and isn't -- no config, no node, or it keeps dying
    Starting, // launched, no heartbeat from it yet
    Degraded, // running, but cut off from Telegram
    Running,  // running and polling Telegram
};

struct BackSeatStatus {
    BackSeatState state = BackSeatState::Disabled;
    std::wstring detail;  // one line for the tooltip; why, when it isn't Running
    int sessions = 0;     // sessions the bridge is tracking, as of its last heartbeat
};

// Installs or removes the hooks and starts or stops the bridge to match
// `enabled`. Idempotent, so it is called at startup and on every config
// reload.
void SyncBackSeat(bool enabled);

// Restarts the bridge if it has died. Cheap; call it from the periodic sync the
// app already runs. Backs off between attempts rather than respawning in a
// tight loop when something is permanently wrong.
void TickBackSeat();

// Stops the bridge, for app shutdown. The job object makes this belt and
// braces rather than the only thing standing between us and an orphan.
void ShutdownBackSeat();

BackSeatStatus GetBackSeatStatus();
