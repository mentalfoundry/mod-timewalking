# mod-timewalking

AzerothCore module that keeps old open-world zones relevant: players and bots above a region's level cap fight there as if they were that level.

| Region | Scaled to | Gear baseline (item level) |
|---|---|---|
| Azeroth (Eastern Kingdoms, Kalimdor, Eversong, Ghostlands, Azuremyst, Bloodmyst) | 60 | 92 (Naxxramas 40) |
| Outland (rest of the Outland map, incl. Isle of Quel'Danas) | 70 | 164 (Sunwell Plateau) |
| Northrend, dungeons, raids, battlegrounds, arenas | not scaled | – |

While scaled:

- Level-difference combat rules (hit, crit, dodge, parry, resist, aggro range, world boss level) treat the player as the cap level against creatures.
- Item stats, armor, weapon damage, gems and enchants above the baseline item level are compressed towards it using the game's item stat budget (`RandPropPoints.dbc`); combat ratings convert as at the cap level.
- Buffs and damage/healing procs from items (trinkets, enchant procs) are scaled like the item.
- Class spell ranks learned above the region's level (damage, healing, damage/healing over time, absorb shields) are brought down to the highest rank of the same spell available at that level. Only the spell's base value is reduced: `(capped rank base + caster bonus) / (real rank base + caster bonus)`. Spells first learned above the region's level use a per-level growth rate measured from the spell data at startup (or a fixed factor, see config).
- Damage taken from creatures is raised to offset the real level's higher base health.
- The "Battling Through Time" debuff (spell 4368) is shown.

Players opt out with `.timewalk off` and back in with `.timewalk on`; `.timewalk` shows the current state.

## Requirements

Needs five core changes that are not in upstream AzerothCore. They are in commit `7637414df` on the **`dazerothcore`** branch of https://github.com/mentalfoundry/azerothcore-wotlk.

About that branch: DazerothCore's server core is not plain AzerothCore. It is AzerothCore (`azerothcore/azerothcore-wotlk`, branch `master`), plus the core changes the Playerbots module needs (`mod-playerbots/azerothcore-wotlk`, branch `Playerbot`), plus our own changes. `dazerothcore` is that last layer: the Playerbots branch with our commits on top. The fork's README explains the layout and how upstream updates are taken in. The five changes themselves are small and self-contained, so they could also be applied to plain AzerothCore.

The changes:

1. **New hook `PlayerScript::OnPlayerGetLevelForTarget`**: lets a module choose the level a player counts as against a target.
2. **`Player::getLevelForTarget` calls that hook.** This existing function feeds the level-difference formulas (spell hit and resist, aggro range, spell armor reduction); before, it always returned the player's real level.
3. **Weapon and defense skill follow that level** (`Unit::GetWeaponSkillValue` / `GetDefenseSkillValue`): lowered by 5 per level of difference, since melee hit, dodge, parry and crit use skill rather than level.
4. **World bosses follow that level too** (`Creature::getLevelForTarget`). Open-world raid bosses such as Azuregos or Lord Kazzak always count as 3 levels above whoever they fight. They used to add 3 to the player's *real* level, so a level 80 timewalking as 60 would face a level 83 boss; now they add 3 to the level the player is fighting as, giving a level 63 boss, the same gap a real level 60 has.
5. **New hook `PlayerScript::OnPlayerApplyItemArmorBefore`**: lets a module change an equipped item's armor (there was no hook for armor).

Without a module using the hooks, all five leave behaviour unchanged.

`EnablePlayerSettings = 1` must be set in `worldserver.conf` (stores the opt-out).

## Configuration

See `conf/mod_timewalking.conf.dist`. Settings apply to a player the next time they enter or leave a scaled region.
