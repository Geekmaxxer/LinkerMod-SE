#pragma once

namespace se::net {

// Installs the verified retail CL_ParseSnapshot pre-primed breakable-glass
// map_restart crash guard (call site 0x005589AF -> 0x00885280).
bool InstallSnapshotGuard();
bool IsSnapshotGuardInstalled();

} // namespace se::net
