using CounterStrikeSharp.API;
using CounterStrikeSharp.API.Core;
using CounterStrikeSharp.API.Modules.Memory;
using CounterStrikeSharp.API.Modules.Timers;
using CounterStrikeSharp.API.Modules.Utils;
using Microsoft.Extensions.Logging;

namespace BotIdentityImpl;

// Presentation reconcile: the native plugin only disguises engine-side
// state (fake flag, SteamID); the scoreboard-visible fields are schema
// writes nobody currently makes, so managed bots keep their Valve profile
// names. BotHiderImpl used to own these writes and was removed with no
// replacement; this loop restores the same behaviour — a 2s poll plus a
// short high-frequency window after lifecycle events that may let the
// engine stomp the fields back.
public sealed partial class BotIdentityImplPlugin
{
    private const int FastApplyTicks = 80; // 80 * 0.25s ≈ 20s burst

    private CounterStrikeSharp.API.Modules.Timers.Timer? _slowApplyTimer;
    private CounterStrikeSharp.API.Modules.Timers.Timer? _fastApplyTimer;
    private int _fastApplyRemaining;
    private bool _presentationMapActive;

    private void StartPresentation()
    {
        _presentationMapActive = true;
        _slowApplyTimer = AddTimer(2.0f, ReconcileManagedPresentation, TimerFlags.REPEAT);
        StartFastApplyWindow();
    }

    private void StopPresentation()
    {
        _presentationMapActive = false;
        _slowApplyTimer?.Kill();
        _slowApplyTimer = null;
        _fastApplyTimer?.Kill();
        _fastApplyTimer = null;
    }

    private void OnPresentationMapStart(string mapName)
    {
        _presentationMapActive = true;
        StartFastApplyWindow();
    }

    private void OnPresentationMapEnd()
    {
        _presentationMapActive = false;
        _fastApplyTimer?.Kill();
        _fastApplyTimer = null;
    }

    private HookResult OnPresentationConnectFull(EventPlayerConnectFull @event, GameEventInfo info)
    {
        StartFastApplyWindow();
        return HookResult.Continue;
    }

    private HookResult OnPresentationPlayerDeath(EventPlayerDeath @event, GameEventInfo info)
    {
        // Engine lifecycle code may overwrite presentation fields on death.
        StartFastApplyWindow();
        return HookResult.Continue;
    }

    private void StartFastApplyWindow()
    {
        if (!_presentationMapActive)
        {
            return;
        }

        _fastApplyRemaining = Math.Max(_fastApplyRemaining, FastApplyTicks);
        if (_fastApplyTimer != null)
        {
            return;
        }

        _fastApplyTimer = AddTimer(0.25f, RunFastApplyTick,
            TimerFlags.REPEAT | TimerFlags.STOP_ON_MAPCHANGE);
    }

    private void RunFastApplyTick()
    {
        if (!_presentationMapActive)
        {
            return;
        }

        ReconcileManagedPresentation();
        if (--_fastApplyRemaining <= 0)
        {
            _fastApplyTimer?.Kill();
            _fastApplyTimer = null;
        }
    }

    private void ReconcileManagedPresentation()
    {
        if (!_presentationMapActive || !_client.IsConnected)
        {
            return;
        }

        foreach (int slot in _client.GetManagedSlots())
        {
            if ((uint)slot >= MaxSlots)
            {
                continue;
            }

            var player = Utilities.GetPlayerFromSlot(slot);
            if (player == null || !player.IsValid)
            {
                continue;
            }

            try
            {
                ReconcilePresentation(slot, player);
            }
            catch (Exception exception)
            {
                Logger.LogDebug(exception, "[BotIdentityImpl] presentation reconcile failed slot={Slot}", slot);
            }
        }
    }

    private void ReconcilePresentation(int slot, CCSPlayerController player)
    {
        var name = _client.GetPersonaName(slot);
        if (name.Length > 0 && !string.Equals(player.PlayerName, name, StringComparison.Ordinal))
        {
            player.PlayerName = name;
            Utilities.SetStateChanged(player, "CBasePlayerController", "m_iszPlayerName");
        }

        var steamId = _client.GetBotSteamId(slot);
        if (steamId != 0 && player.SteamID != steamId)
        {
            Schema.SetSchemaValue(player.Handle, "CBasePlayerController", "m_steamID", steamId);
            Utilities.SetStateChanged(player, "CBasePlayerController", "m_steamID");
        }

        var ping = _client.GetPing(slot);
        if (ping > 0 && player.Ping != (uint)ping)
        {
            // m_iPing is not networked: write the field only, no SetStateChanged.
            player.Ping = (uint)ping;
        }

        var crosshair = _client.GetCrosshairCode(slot);
        if (crosshair.Length > 0 &&
            !string.Equals(player.CrosshairCodes, crosshair, StringComparison.Ordinal))
        {
            player.CrosshairCodes = crosshair;
            Utilities.SetStateChanged(player, "CCSPlayerController", "m_szCrosshairCodes");
        }

        var flair = _client.GetScoreboardFlair(slot);
        if (flair != 0)
        {
            ApplyScoreboardFlair(player, flair);
        }
    }

    private void ApplyScoreboardFlair(CCSPlayerController player, uint itemDefIndex)
    {
        var inventory = player.InventoryServices;
        if (inventory == null)
        {
            return;
        }

        var ranks = inventory.Rank;
        var dirty = false;
        for (var i = 0; i < ranks.Length; i++)
        {
            if ((uint)ranks[i] == itemDefIndex)
            {
                continue;
            }

            ranks[i] = (MedalRank_t)itemDefIndex;
            TrySetStateChanged(player, "CCSPlayerController_InventoryServices", "m_rank", i * sizeof(uint));
            dirty = true;
        }

        if (dirty)
        {
            TrySetStateChanged(player, "CCSPlayerController", "m_pInventoryServices");
        }
    }

    private static void TrySetStateChanged(CBaseEntity entity, string className,
        string fieldName, int extraOffset = 0)
    {
        try
        {
            Utilities.SetStateChanged(entity, className, fieldName, extraOffset);
        }
        catch
        {
            // Scoreboard fields vary across game/CSS builds.
        }
    }
}
