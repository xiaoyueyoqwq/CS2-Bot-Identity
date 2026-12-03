#pragma once

namespace botid {

// Neuters the addip/banip "kick matching clients" sweep inside
// libengine2: it dereferences CServerSideClient::m_NetChannel on every
// fully-connected non-fake client, which crashes on managed bots
// (signon=FULL, fake flag=0, m_NetChannel=NULL). The guard turns the
// sweep into a return-NULL stub at plugin load; the ban insertion
// itself still runs, only the immediate kick of matching online
// clients is skipped. Fails open (no patch) if the code moved.
void InstallBanSweepGuard();
void UninstallBanSweepGuard();

}  // namespace botid
