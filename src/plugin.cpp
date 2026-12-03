// BotIdentity — minimal C++ Metamod plugin
// Converts Native bots to Fake players on connect,
// so CounterStrikeSharp C# plugins can apply Schema-based changes.

#include "plugin.h"
#include "ban_sweep_guard.h"
#include "bot_info.h"
#include "controller_reap.h"
#include "entity_access.h"
#include "identity_sync.h"
#include "shm_pub.h"
#include "ssc_ops.h"
#include "vote_transaction.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <eiface.h>
#include <entity2/entityinstance.h>
#include <entityhandle.h>
#include <interfaces/interfaces.h>
#include <iserver.h>
#include <tier1/convar.h>

PLUGIN_GLOBALVARS();

// API18: SourceHook removed upstream — hooks migrate to KHook::Virtual.
// All six callbacks are observation-only (former MRES_IGNORED) so each
// KHook callback returns Action::Ignore after delegating to the member fn.
#include <khook.hpp>
#include <memory>

using HookConnectedBase =
    KHook::Virtual<IServerGameClients, void, CPlayerSlot, const char*, uint64, const char*, const char*, bool>;
using HookPutInBase =
    KHook::Virtual<IServerGameClients, void, CPlayerSlot, const char*, int, uint64>;
using HookDisconnectBase =
    KHook::Virtual<IServerGameClients, void, CPlayerSlot, ENetworkDisconnectionReason, const char*, uint64, const char*>;
using HookGameFrameBase =
    KHook::Virtual<IServerGameDLL, void, bool, bool, bool>;
using HookConCmdBase =
    KHook::Virtual<ICvar, void, ConCommandRef, const CCommandContext&, const CCommand&>;

static std::unique_ptr<HookConnectedBase>   g_hkConnected;
static std::unique_ptr<HookPutInBase>       g_hkPutIn;
static std::unique_ptr<HookDisconnectBase>  g_hkDisconnect;
static std::unique_ptr<HookGameFrameBase>   g_hkGameFrame;
static std::unique_ptr<HookConCmdBase>      g_hkConCmdPre;
static std::unique_ptr<HookConCmdBase>      g_hkConCmdPost;

PLUGIN_GLOBALVARS();
BotIdentityPlugin g_BotIdentityPlugin;
PLUGIN_EXPOSE(BotIdentityPlugin, g_BotIdentityPlugin);

// KHook callbacks: free functions that forward to the member handlers.
static KHook::Return<void> K_OnClientConnected(IServerGameClients*, CPlayerSlot s, const char* n,
                                             uint64 x, const char* nid, const char* addr, bool fake)
{
    g_BotIdentityPlugin.Hook_OnClientConnected_Post(s, n, x, nid, addr, fake);
    return { KHook::Action::Ignore };
}
static KHook::Return<void> K_ClientPutInServer(IServerGameClients*, CPlayerSlot s, const char* n, int t, uint64 x)
{
    g_BotIdentityPlugin.Hook_ClientPutInServer_Post(s, n, t, x);
    return { KHook::Action::Ignore };
}
static bool s_PostNormalizeSlot[botid::kMaxSlots] = {};
static bool s_BareBotMode = false;
static bool s_DisconnectWritesEnabled = true;
static bool s_ConnStateWriteEnabled = true;
static bool s_KeepControllerFake = false;
// A record that stays fake through disconnect takes the native bot
// teardown path and frees cleanly; clearing m_bFakePlayer makes teardown
// treat it as a real client (no netchan → stall → roster ghost).
static bool s_KeepRecordFake = false;
static bool s_DestroyQueueEnabled = true;

static KHook::Return<void> K_ClientDisconnect(IServerGameClients*, CPlayerSlot s, ENetworkDisconnectionReason r,
                                              const char* n, uint64 x, const char* nid)
{
    g_BotIdentityPlugin.Hook_ClientDisconnect_Pre(s, r, n, x, nid);
    return { KHook::Action::Ignore };
}
static KHook::Return<void> K_ClientDisconnect_Post(IServerGameClients*, CPlayerSlot s, ENetworkDisconnectionReason,
                                                   const char*, uint64, const char*)
{
    const int slot = s.Get();
    if (slot >= 0 && slot < botid::kMaxSlots && s_PostNormalizeSlot[slot]) {
        s_PostNormalizeSlot[slot] = false;
        // Engine disconnect handling just ran for a managed bot; if its
        // record still shows signon>1 it is a teardown-stalled corpse that
        // keeps replicating CMsgPlayerInfo (team-select ghost model).
        if (botid::g_CleanupEnabled) botid::NormalizeCorpseNow(slot);
    }
    return { KHook::Action::Ignore };
}
static KHook::Return<void> K_GameFrame(IServerGameDLL*, bool sim, bool first, bool last)
{
    g_BotIdentityPlugin.Hook_GameFrame_Post(sim, first, last);
    return { KHook::Action::Ignore };
}
static KHook::Return<void> K_ConCmdPre(ICvar*, ConCommandRef c, const CCommandContext& x, const CCommand& a)
{
    g_BotIdentityPlugin.Hook_DispatchConCommand_Pre(c, x, a);
    return { KHook::Action::Ignore };
}
static KHook::Return<void> K_ConCmdPost(ICvar*, ConCommandRef c, const CCommandContext& x, const CCommand& a)
{
    g_BotIdentityPlugin.Hook_DispatchConCommand_Post(c, x, a);
    return { KHook::Action::Ignore };
}

IVEngineServer*     engine      = nullptr;
IServerGameClients* gameclients = nullptr;
IServerGameDLL*     gameserver  = nullptr;
ICvar*              icvar       = nullptr;

class INetworkServerService;
extern INetworkServerService* g_pNetworkServerService;

static bool s_PluginActive = false;
static bool s_MapSuspended = false;
static std::string s_GateMap;

namespace botid {

static int PickFakePing(const BotIdentity* identity) {
    const auto& f = BotInfos().Features();
    if (!f.enableFakePing) return 0;
    // If features provides an explicit base via per-bot "ping", prefer it
    if (identity->ping > 0 && identity->ping < f.fakePingMin)
        return identity->ping;  // small explicit override (e.g. 18)
    if (f.fakePingMax <= f.fakePingMin) return f.fakePingMin;
    return f.fakePingMin + (rand() % (f.fakePingMax - f.fakePingMin + 1));
}

static uint32_t PickScoreboardFlair(const BotIdentity* identity) {
    const auto& f = BotInfos().Features();
    if (!f.enableScoreboardFlair) return 0;
    if (f.scoreboardFlairProbability < 1.0 && (rand() % 1000) >= int(f.scoreboardFlairProbability * 1000.0))
        return 0;  // probability gate failed
    if (identity->scoreboardFlair > 0) return identity->scoreboardFlair;
    return f.defaultScoreboardFlair;  // 0 means no flair
}

void ApplyDisguise(int slot, BotIdentity* identity) {
    if (s_MapSuspended) return;
    if (!identity || identity->applied) return;
    identity->slot = slot;
    if (VoteTransactionActive()) {
        META_CONPRINTF("[BotIdentity] disguise deferred slot=%d name='%s' (native hold)\n",
                       slot, identity->name.c_str());
        return;
    }

    void* client = ResolveClientBySlot(slot);
    if (!client) return;

    int entityIndex = GetEntityIndex(client);

    // Keep the config SteamID64 as-is. Mutating the low 16 bits on recycle
    // breaks Steam CDN avatars for real accounts. GetFree() already refuses
    // to hand the same SteamID64 to two live slots.

    if (!s_KeepRecordFake) ClearFakePlayer(client);
    // Step 2: Write SteamID from the bot list
    WriteSteamId(client, identity->steamId);

    // Step 3: Try to find controller and clear its FakeClientFlags too
    char className[64] = {0};
    void* controller = botid::ResolveEntityInstance(entityIndex, className, sizeof(className));
    if (controller && std::strcmp(className, "cs_player_controller") == 0) {
        if (!s_KeepControllerFake) ClearControllerFakeClientFlag(controller);
        MarkEntityStateChanged(controller);
        botid::SyncControllerIdentity(slot, identity);
    }

    identity->applied = true;

    // Notify Bot-Improver C# plugins via shared memory
    const auto& f = BotInfos().Features();
    botid::PublishAdopt(slot, identity->steamId, identity->name.c_str());
    botid::BumpIncarnation(slot);
    if (f.enableFakePing) {
        int p = PickFakePing(identity);
        if (p > 0) botid::PublishPing(slot, p);
    }
    if (f.enableCrosshair && !identity->crosshair.empty()) {
        botid::PublishCrosshair(slot, identity->crosshair.c_str());
    }
    uint32_t flair = PickScoreboardFlair(identity);
    if (flair > 0) {
        botid::PublishScoreboardFlair(slot, flair);
    }

    META_CONPRINTF("[BotIdentity] disguised slot=%d name='%s' steamid=%llu controller=%s\n",
                   slot, identity->name.c_str(), identity->steamId,
                   controller ? "ok" : "deferred");
}

static void RestoreIdentity(int slot) {
    void* client = ResolveClientBySlot(slot);
    if (!client) return;

    int entityIndex = GetEntityIndex(client);
    char className[64] = {0};
    void* controller = botid::ResolveEntityInstance(entityIndex, className, sizeof(className));

    if (controller && std::strcmp(className, "cs_player_controller") == 0) {
        SetControllerFakeClientFlag(controller);
        MarkEntityStateChanged(controller);
    }
    SetFakePlayer(client);
    WriteSteamId(client, 0);

    // Notify Bot-Improver C# plugins
    botid::PublishRelease(slot);
}

static const char* EngineMapName() {
    if (!g_pNetworkServerService) return "";
    auto* gameServer = g_pNetworkServerService->GetIGameServer();
    if (!gameServer) return "";
    const char* name = gameServer->GetMapName();
    return name ? name : "";
}

static const char* EngineAddonName() {
    if (!g_pNetworkServerService) return "";
    auto* gameServer = g_pNetworkServerService->GetIGameServer();
    if (!gameServer) return "";
    const char* name = gameServer->GetAddonName();
    return name ? name : "";
}

// Prefer GetMapName (same string PluginToggle reads as Server.MapName).
// Workshop maps can leave GetAddonName set after changelevel; do not
// concatenate it onto a later official map or cabin tokens stay hot.
static std::string BuildMapIdentity() {
    const char* map = EngineMapName();
    if (map && map[0]) return map;
    const char* addon = EngineAddonName();
    if (addon && addon[0]) return addon;
    return "";
}

static int ReleaseManagedSlots() {
    ResetVoteTransaction();
    botid::ResetIdentitySync();
    int released = 0;
    for (int slot = 0; slot < kMaxSlots; ++slot) {
        if (!IdentityMgr().IsManaged(slot)) continue;
        RestoreIdentity(slot);
        IdentityMgr().Unmark(slot);
        ++released;
    }
    return released;
}

void ApplyMapGate(const char* mapName) {
    if (!mapName || !mapName[0]) return;
    if (s_GateMap == mapName) return;
    s_GateMap = mapName;

    std::string token;
    const bool match = BotInfos().MapMatchesBlacklist(mapName, &token);
    if (match) {
        const int released = s_MapSuspended ? 0 : ReleaseManagedSlots();
        s_MapSuspended = true;
        META_CONPRINTF("[BotIdentity] map blacklist match='%s' token='%s' suspend=1 managedReleased=%d\n",
                       mapName, token.c_str(), released);
        return;
    }

    if (s_MapSuspended) {
        s_MapSuspended = false;
        META_CONPRINTF("[BotIdentity] map blacklist miss='%s' suspend=0\n", mapName);
        return;
    }
    META_CONPRINTF("[BotIdentity] map blacklist miss='%s' suspend=0\n", mapName);
}

void PollMapGate() {
    const std::string id = BuildMapIdentity();
    if (id.empty()) return;
    ApplyMapGate(id.c_str());
}

// host_workshop_map Arg(1) is often the workshop id, available before
// GetMapName is 'cabin'. Match → suspend now. Miss does not unsuspend:
// the live map is still the previous one until PollMapGate sees it.
void HintMapGate(const char* mapName) {
    if (!mapName || !mapName[0]) return;
    if (!BotInfos().MapMatchesBlacklist(mapName, nullptr)) return;
    ApplyMapGate(mapName);
}

static bool IsMapChangeCommand(const char* name) {
    if (!name || !name[0]) return false;
    return !std::strcmp(name, "host_workshop_map") ||
           !std::strcmp(name, "ds_workshop_changelevel") ||
           !std::strcmp(name, "changelevel") ||
           !std::strcmp(name, "map");
}

static bool IsKickCommand(const char* name) {
    if (!name || !name[0]) return false;
    return !std::strcmp(name, "bot_kick") ||
           !std::strcmp(name, "kick") ||
           !std::strcmp(name, "kickid") ||
           !std::strcmp(name, "banid");
}

static bool IsBotAddCommand(const char* name) {
    if (!name || !name[0]) return false;
    return !std::strcmp(name, "bot_add") ||
           !std::strcmp(name, "bot_add_t") ||
           !std::strcmp(name, "bot_add_ct");
}

static bool IsPopulationCommand(const char* name) {
    return IsKickCommand(name) || IsBotAddCommand(name);
}

// bot_kick all/t/ct walk fake-client flags after the identity window.
// bot_kick <name> matches Valve profile names (status still shows
// BeastTamer). CSS/BQM send the persona (INTEL). Map persona → userid
// and issue kickid while native markers are already applied.
static bool IsBotKickGroupTarget(const char* target) {
    if (!target || !target[0]) return false;
    return !std::strcmp(target, "all") ||
           !std::strcmp(target, "t") ||
           !std::strcmp(target, "ct");
}

static void CopyKickTarget(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == '"' || *src == '\'' || *src == ' ' || *src == '\t') ++src;
    size_t n = std::strlen(src);
    while (n > 0) {
        const char c = src[n - 1];
        if (c != '"' && c != '\'' && c != ' ' && c != '\t') break;
        --n;
    }
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

static int FindManagedSlotByPersonaName(const char* name) {
    if (!name || !name[0]) return -1;
    int found = -1;
    for (int slot = 0; slot < kMaxSlots; ++slot) {
        if (!IdentityMgr().IsManaged(slot)) continue;
        const BotIdentity* identity = IdentityMgr().GetIdentity(slot);
        if (!identity || identity->name != name) continue;
        if (found < 0 || slot > found) found = slot;
    }
    return found;
}

static int NamedBotKickSlot(const char* commandName, const CCommand& arguments, char* targetOut, size_t targetCap) {
    if (targetOut && targetCap) targetOut[0] = '\0';
    if (!commandName || std::strcmp(commandName, "bot_kick") != 0) return -1;
    if (arguments.ArgC() < 2) return -1;

    char target[128];
    CopyKickTarget(arguments.Arg(1), target, sizeof(target));
    if (targetOut && targetCap) {
        size_t n = std::strlen(target);
        if (n >= targetCap) n = targetCap - 1;
        std::memcpy(targetOut, target, n);
        targetOut[n] = '\0';
    }
    if (!target[0] || IsBotKickGroupTarget(target)) return -1;
    return FindManagedSlotByPersonaName(target);
}

static void KickManagedBotByUserId(int slot, const char* target) {
    if (!engine || slot < 0) return;

    void* client = ResolveClientBySlot(slot);
    // 0 is a live userid on this dedicated build (first bot). 65535 is leftover.
    uint16_t userId = client ? ReadUserId(client) : 65535;
    if (userId == 65535) {
        META_CONPRINTF("[BotIdentity] bot_kick named target='%s' slot=%d userid=%u invalid\n",
                       target ? target : "", slot, static_cast<unsigned>(userId));
        return;
    }

    const int collisions = botid::NeutralizeCollidingLeftoverUserIds(slot, userId);
    META_CONPRINTF("[BotIdentity] bot_kick named target='%s' slot=%d -> kickid %u collisions=%d\n",
                   target ? target : "", slot, static_cast<unsigned>(userId), collisions);
    char cmd[64];
    std::snprintf(cmd, sizeof(cmd), "kickid %u\n", static_cast<unsigned>(userId));
    engine->ServerCommand(cmd);
}

static void ApplyPendingDisguises() {
    if (s_MapSuspended) return;
    for (int slot = 0; slot < kMaxSlots; ++slot) {
        if (!IdentityMgr().IsManaged(slot)) continue;
        BotIdentity* identity = IdentityMgr().GetIdentity(slot);
        if (!identity || identity->applied) continue;
        ApplyDisguise(slot, identity);
    }
}

// network_connection.proto: KICKED=39, BANADDED=40, KICKBANADDED=41,
// KICKED_TEAMKILLING=150 .. KICKED_INSECURECLIENT=164.
static bool IsTargetedClientRemovalReason(ENetworkDisconnectionReason reason) {
    const int value = static_cast<int>(reason);
    if (value == 39 || value == 40 || value == 41) return true;
    return value >= 150 && value <= 164;
}

}  // namespace botid

CON_COMMAND_F(botidentity_dump,
              "Dump BotIdentity client/controller occupancy (read-only).",
              FCVAR_NONE)
{
    (void)context;
    (void)args;
    if (!s_PluginActive) return;
    META_CONPRINTF("[BotIdentity] dump version=%s suspended=%d map='%s' live='%s' addon='%s' blacklist=%zu\n",
                   g_BotIdentityPlugin.GetVersion(),
                   s_MapSuspended ? 1 : 0,
                   s_GateMap.c_str(),
                   botid::EngineMapName(),
                   botid::EngineAddonName(),
                   botid::BotInfos().MapBlacklist().size());
    for (const auto& token : botid::BotInfos().MapBlacklist()) {
        META_CONPRINTF("[BotIdentity] dump blacklist token='%s'\n", token.c_str());
    }
    botid::DumpOccupiedClients("botidentity_dump");
    botid::DumpPlayerControllers("botidentity_dump");
    botid::DumpTeamManagers("botidentity_dump");
    botid::DumpGhostEntities("botidentity_dump");
    botid::DumpTeamSelectPositions("botidentity_dump");
}

CON_COMMAND_F(botidentity_disconnect_writes,
              "Toggle disconnect-path writes (spectator move + RestoreIdentity).",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_DisconnectWritesEnabled = std::atoi(args[1]) != 0;
    else
        s_DisconnectWritesEnabled = !s_DisconnectWritesEnabled;
    META_CONPRINTF("[BotIdentity] disconnect_writes=%d\n",
                   s_DisconnectWritesEnabled ? 1 : 0);
}

CON_COMMAND_F(botidentity_destroy_queue,
              "Toggle deferred controller destroy queue on disconnect (0=engine owns teardown).",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_DestroyQueueEnabled = std::atoi(args[1]) != 0;
    else
        s_DestroyQueueEnabled = !s_DestroyQueueEnabled;
    META_CONPRINTF("[BotIdentity] destroy_queue=%d\n",
                   s_DestroyQueueEnabled ? 1 : 0);
}

CON_COMMAND_F(botidentity_vecdump,
              "Dump CTeam member vectors (+1936/+1960) of a manager entity: <entIdx>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 2) {
        META_CONPRINTF("usage: botidentity_vecdump <entIdx>\n");
        return;
    }
    const int entIdx = std::atoi(args[1]);
    char className[64] = {0};
    void* inst = botid::ResolveEntityInstance(entIdx, className, sizeof(className));
    if (!inst) {
        META_CONPRINTF("[BotIdentity] vecdump entIdx=%d: no entity\n", entIdx);
        return;
    }
    auto* raw = reinterpret_cast<unsigned char*>(inst);
    for (int fieldOff : {1936, 1960}) {
        void* mem = nullptr;
        int32_t count = 0;
        std::memcpy(&mem, raw + fieldOff, sizeof(mem));
        std::memcpy(&count, raw + fieldOff + 8, sizeof(count));
        META_CONPRINTF("[BotIdentity] vecdump ent=%d cls='%s' +%d ptr=%p count=%d\n",
                       entIdx, className, fieldOff, mem, count);
        if (!mem || count <= 0 || count > 64) continue;
        auto* handles = reinterpret_cast<uint32_t*>(mem);
        for (int i = 0; i < count; ++i) {
            const uint32_t h = handles[i];
            const int idx = static_cast<int>(h & 0x3FFFu);
            char tc[64] = {0};
            void* t = idx > 0 ? botid::ResolveEntityInstance(idx, tc, sizeof(tc)) : nullptr;
            if (!t) {
                META_CONPRINTF("[BotIdentity]   [%d]=0x%08x idx=%d DEAD\n", i, h, idx);
                continue;
            }
            auto* te = reinterpret_cast<CEntityInstance*>(t);
            const uint32_t lh = static_cast<uint32_t>(te->GetRefEHandle().ToInt());
            META_CONPRINTF("[BotIdentity]   [%d]=0x%08x idx=%d cls='%s' %s\n",
                           i, h, idx, tc, lh == h ? "ok" : "SERIAL-MISMATCH");
        }
    }
}

CON_COMMAND_F(botidentity_vecpoke,
              "Remove element <i> from a manager's member vector: <entIdx> <fieldOff> <i>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 4) {
        META_CONPRINTF("usage: botidentity_vecpoke <entIdx> <fieldOff> <elemIdx>\n");
        return;
    }
    const int entIdx = std::atoi(args[1]);
    const int fieldOff = std::atoi(args[2]);
    const int elemIdx = std::atoi(args[3]);
    char className[64] = {0};
    void* inst = botid::ResolveEntityInstance(entIdx, className, sizeof(className));
    if (!inst) {
        META_CONPRINTF("[BotIdentity] vecpoke ent=%d: no entity\n", entIdx);
        return;
    }
    auto* raw = reinterpret_cast<unsigned char*>(inst);
    void* mem = nullptr;
    int32_t count = 0;
    std::memcpy(&mem, raw + fieldOff, sizeof(mem));
    std::memcpy(&count, raw + fieldOff + 8, sizeof(count));
    if (!mem || count <= 0 || count > 64 || elemIdx < 0 || elemIdx >= count) {
        META_CONPRINTF("[BotIdentity] vecpoke ent=%d +%d: bad vec ptr=%p count=%d elem=%d\n",
                       entIdx, fieldOff, mem, count, elemIdx);
        return;
    }
    auto* handles = reinterpret_cast<uint32_t*>(mem);
    const uint32_t removed = handles[elemIdx];
    for (int i = elemIdx; i < count - 1; ++i) handles[i] = handles[i + 1];
    handles[count - 1] = 0xFFFFFFFFu;
    const int32_t newCount = count - 1;
    std::memcpy(raw + fieldOff + 8, &newCount, sizeof(newCount));
    botid::MarkEntityFieldChanged(inst, static_cast<uint32_t>(fieldOff));
    botid::MarkEntityStateChanged(inst);
    META_CONPRINTF("[BotIdentity] vecpoke ent=%d cls='%s' +%d removed[%d]=0x%08x count=%d->%d\n",
                   entIdx, className, fieldOff, elemIdx, removed, count, newCount);
}

CON_COMMAND_F(botidentity_ctrlfake_keep,
              "Keep controller FL_FAKECLIENT during disguise (0=clear, 1=keep).",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_KeepControllerFake = std::atoi(args[1]) != 0;
    else
        s_KeepControllerFake = !s_KeepControllerFake;
    META_CONPRINTF("[BotIdentity] ctrlfake_keep=%d\n",
                   s_KeepControllerFake ? 1 : 0);
}

CON_COMMAND_F(botidentity_recfake_keep,
              "Keep record m_bFakePlayer during disguise (0=clear, 1=keep).",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_KeepRecordFake = std::atoi(args[1]) != 0;
    else
        s_KeepRecordFake = !s_KeepRecordFake;
    META_CONPRINTF("[BotIdentity] recfake_keep=%d\n",
                   s_KeepRecordFake ? 1 : 0);
}

CON_COMMAND_F(botidentity_scanxuid,
              "Scan entity memory for a u64: <steamid64>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 2) {
        META_CONPRINTF("usage: botidentity_scanxuid <steamid64>\n");
        return;
    }
    const uint64_t needle = std::strtoull(args[1], nullptr, 10);
    botid::ScanEntitiesForU64(needle, "scanxuid");
}

CON_COMMAND_F(botidentity_pospoke,
              "Write team_select occupant xuid: <matchXuid|all> <newXuid>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 3) {
        META_CONPRINTF("usage: botidentity_pospoke <matchXuid|all> <newXuid>\n");
        return;
    }
    botid::PokeTeamSelectXuid(args[1], std::strtoull(args[2], nullptr, 10));
}

CON_COMMAND_F(botidentity_moveteam,
              "Move a live controller to a team via ChangeTeam vtable: <slot> <team>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 3) {
        META_CONPRINTF("usage: botidentity_moveteam <slot> <team>\n");
        return;
    }
    const int slot = std::atoi(args[1]);
    const int team = std::atoi(args[2]);
    void* client = botid::ResolveClientBySlot(slot);
    if (!client) {
        META_CONPRINTF("[BotIdentity] moveteam slot=%d: no record\n", slot);
        return;
    }
    char cls[64] = {0};
    void* ctrl = botid::ResolveEntityInstance(botid::GetEntityIndex(client), cls, sizeof(cls));
    if (!ctrl || std::strcmp(cls, "cs_player_controller") != 0) {
        META_CONPRINTF("[BotIdentity] moveteam slot=%d: no controller cls='%s'\n", slot, cls);
        return;
    }
    bool ok = botid::CallControllerChangeTeam(ctrl, team);
    META_CONPRINTF("[BotIdentity] moveteam slot=%d team=%d ok=%d\n", slot, team, ok ? 1 : 0);
}

CON_COMMAND_F(botidentity_fakeprobe,
              "Set/clear controller FL_FAKECLIENT on a live slot: <slot> <0|1>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 3) {
        META_CONPRINTF("usage: botidentity_fakeprobe <slot> <0|1>\n");
        return;
    }
    const int slot = std::atoi(args[1]);
    const bool set = std::atoi(args[2]) != 0;
    void* client = botid::ResolveClientBySlot(slot);
    if (!client) {
        META_CONPRINTF("[BotIdentity] fakeprobe slot=%d: no record\n", slot);
        return;
    }
    char cls[64] = {0};
    void* ctrl = botid::ResolveEntityInstance(botid::GetEntityIndex(client), cls, sizeof(cls));
    if (!ctrl || std::strcmp(cls, "cs_player_controller") != 0) {
        META_CONPRINTF("[BotIdentity] fakeprobe slot=%d: no controller cls='%s'\n", slot, cls);
        return;
    }
    if (set) botid::SetControllerFakeClientFlag(ctrl);
    else     botid::ClearControllerFakeClientFlag(ctrl);
    botid::MarkEntityStateChanged(ctrl);
    META_CONPRINTF("[BotIdentity] fakeprobe slot=%d fake=%d\n", slot, set ? 1 : 0);
}

CON_COMMAND_F(botidentity_connprobe,
              "Set/clear record-level fake flags on a live slot: <slot> <0|1>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 3) {
        META_CONPRINTF("usage: botidentity_connprobe <slot> <0|1>\n");
        return;
    }
    const int slot = std::atoi(args[1]);
    const bool set = std::atoi(args[2]) != 0;
    void* client = botid::ResolveClientBySlot(slot);
    if (!client) {
        META_CONPRINTF("[BotIdentity] connprobe slot=%d: no record\n", slot);
        return;
    }
    if (set) botid::SetFakePlayer(client);
    else     botid::ClearFakePlayer(client);
    META_CONPRINTF("[BotIdentity] connprobe slot=%d fake=%d\n", slot, set ? 1 : 0);
}

CON_COMMAND_F(botidentity_recdump,
              "Hex dump a client record's first 192 bytes: <slot>.",
              FCVAR_NONE)
{
    if (args.ArgC() < 2) {
        META_CONPRINTF("usage: botidentity_recdump <slot>\n");
        return;
    }
    const int slot = std::atoi(args[1]);
    void* client = botid::ResolveClientBySlot(slot);
    if (!client) {
        META_CONPRINTF("[BotIdentity] recdump slot=%d: no record\n", slot);
        return;
    }
    auto* raw = reinterpret_cast<const unsigned char*>(client);
    for (int off = 0; off < 192; off += 8) {
        uint64_t v = 0;
        std::memcpy(&v, raw + off, 8);
        META_CONPRINTF("[BotIdentity] rec slot=%d +%3d=0x%016llx\n", slot, off,
                       static_cast<unsigned long long>(v));
    }
}

CON_COMMAND_F(botidentity_cleanup,
              "Toggle cleanup writes (reap/sweep/destroy/normalize).",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        botid::g_CleanupEnabled = std::atoi(args[1]) != 0;
    else
        botid::g_CleanupEnabled = !botid::g_CleanupEnabled;
    META_CONPRINTF("[BotIdentity] cleanup=%d\n", botid::g_CleanupEnabled ? 1 : 0);
}

CON_COMMAND_F(botidentity_connstate_write,
              "Toggle m_iConnected=Disconnected write on managed-bot teardown.",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_ConnStateWriteEnabled = std::atoi(args[1]) != 0;
    else
        s_ConnStateWriteEnabled = !s_ConnStateWriteEnabled;
    META_CONPRINTF("[BotIdentity] connstate_write=%d\n",
                   s_ConnStateWriteEnabled ? 1 : 0);
}

CON_COMMAND_F(botidentity_bare_bots,
              "Toggle bare-bot mode (skip management+disguise for new bots)",
              FCVAR_NONE)
{
    if (args.ArgC() >= 2)
        s_BareBotMode = std::atoi(args[1]) != 0;
    else
        s_BareBotMode = !s_BareBotMode;
    META_CONPRINTF("[BotIdentity] bare-bot mode=%d\n", s_BareBotMode ? 1 : 0);
}

CON_COMMAND_F(botidentity_leftover_test,
              "Test engine release paths on a dead client slot: <slot> <mode> [reason].",
              FCVAR_NONE)
{
    (void)context;
    if (!s_PluginActive) return;
    if (args.ArgC() < 3) {
        META_CONPRINTF("usage: botidentity_leftover_test <slot> <mode 0=DisconnectClient|1=KickClient|2=SetFake|6=RemoveFromGame|8=StagedDisconnect|9=StagedDisconnect+Remove> [reason]\n");
        return;
    }
    const int slot = atoi(args[1]);
    const int mode = atoi(args[2]);
    const int reason = args.ArgC() >= 4 ? atoi(args[3]) : 3;
    botid::TestLeftoverRelease(slot, mode, reason);
}

void BotIdentityPlugin::Hook_OnClientConnected_Post(
    CPlayerSlot slot, const char* pszName, uint64 xuid,
    const char* /*pszNetworkID*/, const char* /*pszAddress*/, bool bFakePlayer)
{
    int slotIdx = slot.Get();
    if (!s_PluginActive) return;
    if (slotIdx < 0 || slotIdx >= botid::kMaxSlots) return;
    if (pszName && (std::strncmp(pszName, "HLTV", 4) == 0 ||
                    std::strcmp(pszName, "SourceTV") == 0)) return;
    if (s_MapSuspended) {
        if (botid::IdentityMgr().IsManaged(slotIdx)) {
            botid::IdentityMgr().Unmark(slotIdx);
            botid::PublishRelease(slotIdx);
            botid::ResetVoteTransactionSlot(slotIdx);
        }
        return;
    }

    // If this slot was previously managed, ALWAYS release the shm state
    // before we determine whether to re-disguise. This prevents stale
    // entries from surviving across bot→real-player slot reassignments.
    if (botid::IdentityMgr().IsManaged(slotIdx)) {
        botid::IdentityMgr().Unmark(slotIdx);
        botid::PublishRelease(slotIdx);
        botid::ResetVoteTransactionSlot(slotIdx);
    }

    // Real players have non-zero xuid; bots have xuid=0
    if (xuid != 0) return;
    // Also skip real players by bFakePlayer (belt-and-suspenders)
    if (!bFakePlayer) return;

    // DIAGNOSTIC: bare-bot mode skips management+disguise entirely so a
    // kicked bot exercises the engine teardown path untouched by us.
    if (s_BareBotMode) {
        META_CONPRINTF("[BotIdentity] bare-bot slot=%d name='%s': not managed\n",
                       slotIdx, pszName ? pszName : "?");
        return;
    }

    botid::NotifyIdentityBound(slotIdx);
    botid::BotIdentity* identity = botid::BotInfos().GetFree();
    if (!identity) {
        META_CONPRINTF("[BotIdentity] OnClientConnected no free identity slot=%d\n", slotIdx);
        return;
    }

    // Find index in vector
    int botIndex = -1;
    for (int i = 0; i < botid::BotInfos().Count(); ++i) {
        if (botid::BotInfos().GetByIndex(i) == identity) { botIndex = i; break; }
    }
    if (botIndex < 0) return;
    botid::IdentityMgr().Mark(slotIdx, botIndex);
    botid::ApplyDisguise(slotIdx, identity);

    return;
}

void BotIdentityPlugin::Hook_ClientPutInServer_Post(
    CPlayerSlot slot, const char* /*pszName*/, int /*type*/, uint64 /*xuid*/)
{
    if (!s_PluginActive || s_MapSuspended) return;

    int slotIdx = slot.Get();
    if (slotIdx < 0 || slotIdx >= botid::kMaxSlots) return;
    if (!botid::IdentityMgr().IsManaged(slotIdx)) return;

    botid::BotIdentity* identity = botid::IdentityMgr().GetIdentity(slotIdx);
    if (!identity || identity->applied) return;

    // Retry disguise — entity controller should exist now
    botid::ApplyDisguise(slotIdx, identity);

    return;
}

void BotIdentityPlugin::Hook_ClientDisconnect_Pre(
    CPlayerSlot slot, ENetworkDisconnectionReason reason, const char* /*pszName*/,
    uint64 /*xuid*/, const char* /*pszNetworkID*/)
{
    if (!s_PluginActive || s_MapSuspended) return;

    int slotIdx = slot.Get();
    if (slotIdx < 0 || slotIdx >= botid::kMaxSlots) return;
    if (!botid::IdentityMgr().IsManaged(slotIdx)) return;

    // A vote transaction may hold a snapshot for this slot; drop it before
    // the entity goes away so the restore path cannot touch freed objects.
    botid::ResetVoteTransactionSlot(slotIdx);
    botid::NotifyIdentityDisconnected(slotIdx);

    const bool kickRemoval = botid::IsTargetedClientRemovalReason(reason);
    // DIAGNOSTIC GATE: botidentity_disconnect_writes 0 skips spectator move
    // + RestoreIdentity to isolate which write produces roster ghosts.
    if (s_DisconnectWritesEnabled && kickRemoval) {
        botid::MoveManagedBotToSpectator(slotIdx);
    }

    void* client = botid::ResolveClientBySlot(slotIdx);
    if (s_DisconnectWritesEnabled) botid::RestoreIdentity(slotIdx);

    // Ghost experiment: write m_iConnected=Disconnected on the corpse-bound
    // controller before any entity removal, so the field delta replicates
    // like a real teardown would emit. The client's M roster may key off
    // this field rather than entity death.
    if (s_ConnStateWriteEnabled && client) {
        const int entIdx = botid::GetEntityIndex(client);
        char cls[64] = {0};
        void* ctrl = botid::ResolveEntityInstance(entIdx, cls, sizeof(cls));
        if (ctrl && std::strcmp(cls, "cs_player_controller") == 0 &&
            !botid::IsEntityBeingDeleted(ctrl)) {
            botid::WriteControllerConnectedState(ctrl, 4);
            botid::MarkEntityStateChanged(ctrl);
            META_CONPRINTF("[BotIdentity] connstate write slot=%d entIdx=%d\n",
                           slotIdx, entIdx);
        }
    }

    if (client && kickRemoval && s_DestroyQueueEnabled) {
        botid::QueueControllerRemovalForClient(client, slotIdx);
    }
    botid::IdentityMgr().Unmark(slotIdx);
    // Any managed disconnect can leave a teardown-stalled corpse; ask the
    // post hook to normalize the record right after the engine's own path.
    s_PostNormalizeSlot[slotIdx] = true;

    return;
}

bool BotIdentityPlugin::Load(PluginId id, ISmmAPI* ismm, char* error, size_t maxlen, bool late) {
    PLUGIN_SAVEVARS();
    ismm_ = ismm;
    // ISmmPlugin::OnLevelInit is not called unless this plugin is in
    // CPlugin::m_Events. host_workshop_map into cabin never reached the
    // 0.1.32 override because AddListener was missing.
    ismm->AddListener(this, this);

    GET_V_IFACE_CURRENT(GetEngineFactory, engine, IVEngineServer, INTERFACEVERSION_VENGINESERVER);
    GET_V_IFACE_CURRENT(GetEngineFactory, icvar, ICvar, CVAR_INTERFACE_VERSION);

    // tier1/convar.cpp (compiled into this .so) dereferences its own g_pCVar
    // global inside ConCommandRef::GetName()/GetRawData(); it must be set
    // before the DispatchConCommand hooks below can safely run.
    g_pCVar = icvar;
    GET_V_IFACE_ANY(GetServerFactory, gameclients, IServerGameClients, INTERFACEVERSION_SERVERGAMECLIENTS);
    GET_V_IFACE_ANY(GetEngineFactory, gameserver, IServerGameDLL, INTERFACEVERSION_SERVERGAMEDLL);
    GET_V_IFACE_ANY(GetEngineFactory, g_pNetworkServerService, INetworkServerService, NETWORKSERVERSERVICE_INTERFACE_VERSION);

    // Resolve GameResourceService for entity lookups
    void* gameResourceService = ismm->GetEngineFactory(false)("GameResourceServiceServerV001", nullptr);
    botid::SetGameResourceServicePtr(gameResourceService);
    META_CONPRINTF("[BotIdentity] gameResourceService=%p\n", gameResourceService);

    // Initialize shared memory for Bot-Improver C# integration
    if (!botid::InitSharedMemory()) {
        ismm->ConPrintf("[BotIdentity] warning: shared memory init failed\n");
    }

    std::string gamedataPath = ismm->GetBaseDir();
    gamedataPath += "/addons/BotIdentity/gamedata.json";
    botid::LoadGamedata(gamedataPath.c_str());
    botid::ResolveUtilRemove(gameclients);
    META_CONPRINTF("[BotIdentity] UTIL_Remove=%s module='%s'\n",
                   botid::UtilRemoveTarget() ? "ok" : "fail",
                   botid::UtilRemoveModulePath());
    META_CONPRINTF("[BotIdentity] ChangeTeam=%s index=%d\n",
                   botid::ChangeTeamVtableIndex() >= 0 ? "ok" : "fail",
                   botid::ChangeTeamVtableIndex());
    botid::InstallBanSweepGuard();

    std::string baseDir = ismm->GetBaseDir();

    std::string featuresPath = baseDir + "/addons/BotIdentity/config.json";
    botid::BotInfos().LoadFeatures(featuresPath.c_str());

    botid::BotListSelection botList = botid::SelectBotList(baseDir);
    bool loadedBots = botid::BotInfos().LoadBots(botList.absolutePath.c_str());
    if (!loadedBots || botid::BotInfos().Count() <= 0) {
        if (botList.matched != "default") {
            ismm->ConPrintf("[BotIdentity] warning: failed to load %s, falling back to bots.json\n",
                            botList.relativeFile.c_str());
            botList.matched = "default";
            botList.relativeFile = "bots.json";
            botList.absolutePath = baseDir + "/addons/BotIdentity/bots.json";
            botid::BotInfos().LoadBots(botList.absolutePath.c_str());
        }
    }

    ismm->ConPrintf("[BotIdentity] language css=%s matched=%s file=%s\n",
                    botList.cssLanguageFound ? botList.cssLanguage.c_str() : "(missing)",
                    botList.matched.c_str(),
                    botList.relativeFile.c_str());
    ismm->ConPrintf("[BotIdentity] loaded version=%s bot_count=%d fakePing=%d-%d jitter=%d%% flair=%.0f%% voteHoldFrames=%d mapBlacklist=%zu ctrlSteamIdWrite=scan sidReuseMutate=off\n",
                    GetVersion(),
                    botid::BotInfos().Count(),
                    botid::BotInfos().Features().fakePingMin,
                    botid::BotInfos().Features().fakePingMax,
                    botid::BotInfos().Features().pingJitterPercent,
                    botid::BotInfos().Features().scoreboardFlairProbability * 100.0,
                    botid::BotInfos().Features().voteTransactionHoldFrames,
                    botid::BotInfos().MapBlacklist().size());

    srand(static_cast<unsigned int>(time(nullptr)));

    if (!KHook::__exported__khook)
    {
        std::snprintf(error, maxlen, "KHook support required (API >= 18)");
        return false;
    }
    g_hkConnected  = std::make_unique<HookConnectedBase>(&IServerGameClients::OnClientConnected, nullptr, &K_OnClientConnected);
    g_hkPutIn      = std::make_unique<HookPutInBase>(&IServerGameClients::ClientPutInServer, nullptr, &K_ClientPutInServer);
    g_hkDisconnect = std::make_unique<HookDisconnectBase>(&IServerGameClients::ClientDisconnect, &K_ClientDisconnect, &K_ClientDisconnect_Post);
    g_hkGameFrame  = std::make_unique<HookGameFrameBase>(&IServerGameDLL::GameFrame, nullptr, &K_GameFrame);
    g_hkConCmdPre  = std::make_unique<HookConCmdBase>(&ICvar::DispatchConCommand, &K_ConCmdPre, nullptr);
    g_hkConCmdPost = std::make_unique<HookConCmdBase>(&ICvar::DispatchConCommand, nullptr, &K_ConCmdPost);
    g_hkConnected->Add(gameclients);
    g_hkPutIn->Add(gameclients);
    g_hkDisconnect->Add(gameclients);
    g_hkGameFrame->Add(gameserver);
    g_hkConCmdPre->Add(icvar);
    g_hkConCmdPost->Add(icvar);

    META_CONPRINTF("[BotIdentity] hooks installed: gameclients=%p\n", (void*)gameclients);

    srand((unsigned int)time(nullptr));
    ConVar_Register(FCVAR_RELEASE | FCVAR_GAMEDLL);
    s_PluginActive = true;
    botid::PollMapGate();
    return true;
}

bool BotIdentityPlugin::Unload(char* error, size_t maxlen) {
    s_PluginActive = false;
    s_MapSuspended = false;
    s_GateMap.clear();
    m_PopulationCommandDepth = 0;

    botid::ResetReapState();
    botid::ResetVoteTransaction();
    botid::ResetIdentitySync();

    g_hkConnected.reset();
    g_hkPutIn.reset();
    g_hkDisconnect.reset();
    g_hkGameFrame.reset();
    g_hkConCmdPre.reset();
    g_hkConCmdPost.reset();

    botid::UninstallBanSweepGuard();
    botid::ShutdownSharedMemory();
    ConVar_Unregister();
    META_CONPRINTF("[BotIdentity] unloaded\n");
    return true;
}

void BotIdentityPlugin::AllPluginsLoaded() {
}

void BotIdentityPlugin::OnLevelInit(char const* pMapName, char const* /*pMapEntities*/,
                                    char const* /*pOldLevel*/, char const* /*pLandmarkName*/,
                                    bool /*loadGame*/, bool /*background*/)
{
    botid::ResetReapState();
    if (pMapName && pMapName[0])
        botid::ApplyMapGate(pMapName);
    botid::PollMapGate();
}

void BotIdentityPlugin::Hook_DispatchConCommand_Pre(
    ConCommandRef command, const CCommandContext& /*ctx*/, const CCommand& arguments)
{
    if (!s_PluginActive || s_MapSuspended || !command.IsValidRef()) return;
    const char* name = command.GetName();
    if (!std::strcmp(name, "callvote")) {
        botid::BeginVoteTransaction();
    } else if (botid::IsKickCommand(name)) {
        char namedTarget[128];
        const int namedSlot = botid::NamedBotKickSlot(name, arguments, namedTarget, sizeof(namedTarget));
        if (namedSlot >= 0) {
            // BQM -1: leave T/CT while still disguised, then native-mark
            // only this slot so remaining scoreboard rows keep their SteamIDs.
            botid::MoveManagedBotToSpectator(namedSlot);
            if (!botid::VoteTransactionActive() || m_PopulationCommandDepth != 0) {
                botid::BeginVoteTransactionForSlot(namedSlot);
                ++m_PopulationCommandDepth;
                META_CONPRINTF("[BotIdentity] %s named identity transaction begin slot=%d\n",
                               name, namedSlot);
            } else {
                META_CONPRINTF("[BotIdentity] %s named identity transaction reuse vote window slot=%d\n",
                               name, namedSlot);
            }
            botid::KickManagedBotByUserId(namedSlot, namedTarget);
        } else if (!std::strcmp(name, "bot_kick") && namedTarget[0] &&
                   !botid::IsBotKickGroupTarget(namedTarget)) {
            META_CONPRINTF("[BotIdentity] bot_kick named target='%s' no managed match\n",
                           namedTarget);
        } else {
            // bot_kick all (BQM 移除所有) / bare bot_kick: leave T/CT while
            // still disguised so the team-select backdrop drops occupancy.
            // Do not Pre-ChangeTeam bot_kick t/ct — engine would see an
            // empty team (0.1.24 fake-death). Those stay Disconnect_Pre.
            if (!std::strcmp(name, "bot_kick") &&
                (!namedTarget[0] || !std::strcmp(namedTarget, "all"))) {
                for (int slot = 0; slot < botid::kMaxSlots; ++slot)
                    botid::MoveManagedBotToSpectator(slot);
            }
            // Reuse an in-flight vote window so this Post cannot cancel its hold.
            if (!botid::VoteTransactionActive() || m_PopulationCommandDepth != 0) {
                botid::BeginVoteTransaction();
                ++m_PopulationCommandDepth;
                META_CONPRINTF("[BotIdentity] %s identity transaction begin\n", name);
            } else {
                META_CONPRINTF("[BotIdentity] %s identity transaction reuse vote window\n", name);
            }
        }
    } else if (botid::IsBotAddCommand(name)) {
        // Native hold + bot_quota 0 kicks the new bot before disguise.
        // Close any kick/vote window first so ApplyDisguise can run in
        // OnClientConnected / ClientPutInServer during this command.
        if (botid::VoteTransactionActive()) {
            botid::ForceEndVoteTransaction();
            META_CONPRINTF("[BotIdentity] %s ended native hold before add\n", name);
        }
    }
    return;
}

void BotIdentityPlugin::Hook_DispatchConCommand_Post(
    ConCommandRef command, const CCommandContext& /*ctx*/, const CCommand& arguments)
{
    if (!command.IsValidRef()) return;
    const char* name = command.GetName();
    if (botid::IsMapChangeCommand(name)) {
        if (arguments.ArgC() >= 2)
            botid::HintMapGate(arguments.Arg(1));
        botid::PollMapGate();
        return;
    }
    if (s_MapSuspended) return;
    if (!std::strcmp(name, "callvote")) {
        if (botid::VoteTransactionActive()) {
            botid::ScheduleVoteTransactionEnd(
                botid::BotInfos().Features().voteTransactionHoldFrames);
        }
        return;
    }
    if (botid::IsKickCommand(name)) {
        if (m_PopulationCommandDepth != 0) {
            --m_PopulationCommandDepth;
            if (m_PopulationCommandDepth == 0) {
                botid::ScheduleVoteTransactionEnd(
                    botid::BotInfos().Features().voteTransactionHoldFrames);
                META_CONPRINTF("[BotIdentity] %s identity transaction scheduled hold\n", name);
            }
        }
    }
    if (botid::IsPopulationCommand(name)) {
        if (botid::IsBotAddCommand(name)) {
            botid::ApplyPendingDisguises();
        }
        // Hibernate with 0 humans often skips GameFrame; leftovers are
        // queued in Disconnect during this command. Drain even when this
        // Post reuses an already-open vote window (depth stays 0).
        botid::DrainPendingControllerRemovals();
        botid::DrainPendingControllerRemovals();
        botid::ReapOrphanControllers();
        botid::DumpOccupiedClients(name);
        botid::DumpPlayerControllers(name);
        botid::DumpTeamManagers(name);
    }
    return;
}

void BotIdentityPlugin::Hook_GameFrame_Post(bool /*simulating*/, bool /*bFirstTick*/, bool /*bLastTick*/) {
    if (!s_PluginActive) return;

    // Same reason PluginToggle waits for OnServerPreWorldUpdate: map name
    // is empty at Load() and may stay empty through OnLevelInit on
    // host_workshop_map. Re-evaluate even while already suspended so
    // leaving cabin can resume hosting.
    botid::PollMapGate();
    if (s_MapSuspended) return;

    botid::TickVoteTransaction();
    botid::TickIdentitySync();
    botid::DrainPendingControllerRemovals();

    const auto& f = botid::BotInfos().Features();
    if (!f.enableFakePing) return;

    // Wall-clock based timer that fires every ~30s
    auto now = std::chrono::steady_clock::now();
    double nowSec = std::chrono::duration<double>(now.time_since_epoch()).count();
    if (m_LastJitterTime == 0.0) m_LastJitterTime = nowSec;
    if (nowSec - m_LastJitterTime < 30.0) return;
    m_LastJitterTime = nowSec;

    int pct = f.pingJitterPercent > 0 ? f.pingJitterPercent : 30;
    int jitteredCount = 0;
    for (int slot = 0; slot < botid::kMaxSlots; ++slot) {
        if (!botid::IdentityMgr().IsManaged(slot)) continue;
        botid::BotIdentity* identity = botid::IdentityMgr().GetIdentity(slot);
        if (!identity || identity->ping <= 0) continue;

        int base = identity->ping;
        int range = (base * pct) / 100; if (range < 2) range = 2;
        int jitter = base + (rand() % (2 * range + 1)) - range;
        if (jitter < 5) jitter = 5;
        if (jitter > 250) jitter = 250;

        botid::PublishPing(slot, jitter);
        jitteredCount++;
    }
    if (jitteredCount > 0) {
        META_CONPRINTF("[BotIdentity] ping_jitter %d bots (jitter=%d%%)\n", jitteredCount, pct);
    }
}
