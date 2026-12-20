#pragma once

namespace FeatureGates
{

// Marker files live under %APPDATA%\Orion. Disabled libraries are skipped when
// an environment is created; changing a marker takes effect on next inject /
// teleport, not by unloading an already-running script's library.
bool OthEnabled();
bool RaknetEnabled();

// Runtime gates polled from a cached marker check (at most twice a second):
// Logs() follows %APPDATA%\Orion\logs.on, AutoUpdateEnabled() follows
// auto-update.on, AutoExecEnabled() is on by default unless autoexec.off is
// present, while InternalUI() is on by default unless
// %APPDATA%\Orion\internal-ui.off is present. FpsOverlayEnabled() follows
// %APPDATA%\Orion\fps-overlay.on and is off by default.
bool Logs();
bool InternalUI();
bool AutoUpdateEnabled();
bool AutoExecEnabled();
// Off by default; follows %APPDATA%\\Orion\\mcp.on.
bool McpEnabled();
bool FpsOverlayEnabled();

void SetOthEnabled(bool enabled);
void SetRaknetEnabled(bool enabled);
void SetLogsEnabled(bool enabled);
void SetInternalUIEnabled(bool enabled);
void SetAutoUpdateEnabled(bool enabled);
void SetAutoExecEnabled(bool enabled);
void SetMcpEnabled(bool enabled);
void SetFpsOverlayEnabled(bool enabled);
} // namespace FeatureGates
