# STweaks

Server-side LeviLamina tweaks for bug fixes and configurable gameplay rules.

## Build

```powershell
xmake f -y -p windows -a x64 -m release
xmake
```

The packaged plugin is written to `bin/STweaks`.

## Configuration

On first plugin load, STweaks creates `config.json` in its LeviLamina configuration directory. After editing it, run
`/stweaks reload` as an administrator to apply the new configuration without reloading the plugin.

The configuration supports:

- Feature switches for chunk, bundle, dimension-transfer inventory, silverfish, portal, wither, explosion, and loot behavior.
- Portal-mob `allowlist` and `denylist` policies using entity type IDs.
- Multiple prioritized 3D AABB rules for wither summoning and explosions.
- Per-explosion-rule block breaking, fire, and entity damage controls.
- Configurable bonus loot rules with exact or ECMAScript regular-expression block matchers.
- Loot conditions for player mining and Silk Touch, plus independent or single-selection permille drop chances.

The first matching AABB rule wins. Loot regular expressions are compiled while loading the configuration; invalid rules
are ignored and reported in the server log.

## Dimension-Transfer Inventory Guard

`features.guardDimensionTransferInventory` is enabled by default. When BDS sends a `ChangeDimension` packet (61) to
a player, STweaks rejects that connection's direct `InventoryTransaction` (30) and `ItemStackRequest` (147) packets,
and `PlayerAuthInput` (144) frames that carry an inventory mutation, until the matching server-side transfer finalizes,
plus one complete subsequent server-thread tick. A later transfer for the same connection replaces the earlier guard,
so its release countdown cannot remove the newer guard. Disabling the setting stops new guards but lets an in-progress
transfer finish safely.

If the matching completion never arrives, the guard quarantines the connection after
`dimensionTransferGuard.timeoutSeconds` (default: 10; clamped to 1-120), rejects further inbound application packets,
and disconnects that same connection on the next server tick with `dimensionTransferGuard.kickMessage`.

This is targeted containment for the transition window. It does not inspect or repair inventory state.

## License

CC0-1.0, based on the LeviLamina mod template.
