# back-seat's Claude Code hook client.
#
# One script for every event back-seat listens to. It forwards the hook payload
# to the local bridge and, for the two events that carry a decision, passes the
# bridge's answer back to Claude Code on stdout.
#
# Configure it in each Claude profile's settings.json on SessionStart,
# SessionEnd, Notification, Stop and PermissionRequest -- see
# back-seat/settings-snippet.json for the exact JSON, and back-seat/README.md
# for the walkthrough.
#
# Design rule: this script must never be the reason a session stalls or a tool
# call is decided. If the bridge is not running, is stale, or errors, it exits
# silently with no output, which leaves Claude Code's own behaviour untouched --
# the editor shows its normal Allow/Deny dialog and the turn ends as usual.

$ErrorActionPreference = 'Stop'

# Treat the bridge as absent unless its heartbeat is this fresh. The bridge
# rewrites bridge.json every 10s, so a minute of silence means it is gone and
# we should get out of the way rather than wait on a dead port.
$heartbeatMaxAgeSeconds = 60

function Exit-Silently {
    exit 0
}

try {
    $stdin = [Console]::OpenStandardInput()
    $reader = New-Object System.IO.StreamReader($stdin, [System.Text.Encoding]::UTF8)
    $raw = $reader.ReadToEnd()
    if ([string]::IsNullOrWhiteSpace($raw)) { Exit-Silently }
    $payload = $raw | ConvertFrom-Json
} catch {
    Exit-Silently
}

$event = $payload.hook_event_name
if ([string]::IsNullOrWhiteSpace($event)) { Exit-Silently }

# state/ sits next to hooks/ under back-seat/.
$heartbeatFile = Join-Path (Split-Path -Parent $PSScriptRoot) 'state\bridge.json'
try {
    if (-not (Test-Path $heartbeatFile)) { Exit-Silently }
    $beat = Get-Content -Raw -LiteralPath $heartbeatFile | ConvertFrom-Json
    $ageSeconds = ([DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() - [double]$beat.at) / 1000.0
    if ($ageSeconds -gt $heartbeatMaxAgeSeconds) { Exit-Silently }
    $port = [int]$beat.port
} catch {
    Exit-Silently
}

# The inbox socket path and token reach hooks as environment variables and
# nowhere else, so pass them along rather than writing the token to disk.
try {
    $payload | Add-Member -NotePropertyName messaging_socket -NotePropertyValue $env:CLAUDE_CODE_MESSAGING_SOCKET -Force
    $payload | Add-Member -NotePropertyName config_dir -NotePropertyValue $env:CLAUDE_CONFIG_DIR -Force
} catch {
}

switch ($event) {
    'PermissionRequest' {
        # Long wait by design: the prompt has already stopped the session, and
        # this is where a Telegram verdict comes back. Keep this below the
        # hook's own `timeout` in settings.json so the bridge's fallback wins
        # rather than Claude Code killing the hook.
        $endpoint = 'permission'; $timeoutSeconds = 570; $wantsOutput = $true
    }
    'Stop' {
        $endpoint = 'stop'; $timeoutSeconds = 15; $wantsOutput = $true
    }
    { $_ -in @('SessionStart', 'SessionEnd', 'Notification', 'UserPromptSubmit') } {
        # Fire and forget. UserPromptSubmit in particular is on the path of
        # every prompt you type, so it must never make the editor feel slow:
        # the bridge answers as soon as it has queued the text, and a failure
        # here is a missing mirror in Telegram, nothing more.
        $endpoint = 'event'; $timeoutSeconds = 10; $wantsOutput = $false
    }
    default { Exit-Silently }
}

try {
    $body = $payload | ConvertTo-Json -Depth 32 -Compress
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($body)
    $response = Invoke-WebRequest -Uri "http://127.0.0.1:$port/$endpoint" `
        -Method Post -Body $bytes -ContentType 'application/json' `
        -TimeoutSec $timeoutSeconds -UseBasicParsing
} catch {
    Exit-Silently
}

if (-not $wantsOutput) { Exit-Silently }

$content = $response.Content
if ([string]::IsNullOrWhiteSpace($content)) { Exit-Silently }
if ($content.Trim() -eq '{}') { Exit-Silently }

# Pass the bridge's JSON through verbatim: re-serializing it here risks
# changing the decision shape Claude Code expects.
[Console]::Out.Write($content)
exit 0
