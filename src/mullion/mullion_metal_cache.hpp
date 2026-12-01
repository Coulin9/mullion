#pragma once

namespace mullion {

// Configures Metal's per-game shader cache directory (and writes meta.json in
// native builds). Must run before the first Metal device query
// (MTLCopyAllDevices). Safe to call multiple times: subsequent calls after the
// first configuration are no-ops.
void InitializeMetalCachePath();

} // namespace mullion
