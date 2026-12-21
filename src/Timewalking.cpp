/*
 * mod-timewalking
 *
 * Players (and bots) above a region's level cap are scaled down to it in that region's open world:
 * Azeroth to level 60, Outland to level 70, Northrend and instances untouched.
 *
 *  - Level-difference combat rules: Player::getLevelForTarget (core hook OnPlayerGetLevelForTarget)
 *    returns the cap level against creatures, which also lowers weapon/defense skill.
 *  - Gear: item stats, armor, weapon damage, gems and enchants above the region's baseline item
 *    level are compressed towards it using the item stat budget (RandPropPoints.dbc); combat
 *    ratings are converted as at the cap level (gtCombatRatings.dbc).
 *  - Item buffs and item damage/heal procs are scaled by the same ratio as the item.
 *  - Damage taken from creatures is raised so the real-level base health counts as the cap
 *    level's base health.
 *
 * The scaling in effect is stored on the player (TimewalkInfo) and only changes in Retarget(),
 * between _RemoveAllItemMods() and _ApplyAllItemMods(), so every item's stats are added and
 * removed with the same numbers.
 */

#include "Chat.h"
#include "Config.h"
#include "Creature.h"
#include "DBCStores.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

using namespace Acore::ChatCommands;

namespace
{
    enum TimewalkRegion : uint8
    {
        REGION_NONE    = 0,
        REGION_AZEROTH = 1,
        REGION_OUTLAND = 2
    };

    constexpr uint32 MAP_EASTERN_KINGDOMS = 0;
    constexpr uint32 MAP_KALIMDOR         = 1;
    constexpr uint32 MAP_OUTLAND          = 530;

    // Player setting (character_settings): index 0 = opted out
    char const* const SETTING_SOURCE   = "mod-timewalking";
    constexpr uint32 SETTING_OPT_OUT   = 0;

    char const* const DATA_KEY         = "Timewalking";

    // Spell -> item level of its source item; weapon enchant procs use the main hand item level
    constexpr uint32 ITEM_LEVEL_FROM_MAIN_HAND = std::numeric_limits<uint32>::max();

    struct TimewalkConfig
    {
        bool enable = true;
        uint8 azerothLevel = 60;
        uint8 outlandLevel = 70;
        uint32 azerothItemLevel = 92;
        uint32 outlandItemLevel = 164;
        float compression = 0.04f;
        bool scaleItemSpells = true;
        bool scaleSpellRanks = true;
        float spellLevelFallback = 0.0f; // 0 = measured growth curve
        bool healthCompensation = true;
        float damageDone = 1.0f;
        float damageTaken = 1.0f;
        float healingDone = 1.0f;
        float petDamageDone = 0.5f;
        float petDamageTaken = 1.5f;
        uint32 debuffSpellId = 4368; // Battling Through Time
    };

    TimewalkConfig sTimewalkConfig;

    // Zones on the Outland map that are geographically in Azeroth
    std::unordered_set<uint32> const AzerothZonesOnOutlandMap =
    {
        3430, // Eversong Woods
        3433, // Ghostlands
        3455, // The North Sea
        3479, // The Veiled Sea
        3487, // Silvermoon City
        3524, // Azuremyst Isle
        3525, // Bloodmyst Isle
        3557, // The Exodar
    };

    std::unordered_map<uint32, uint32> sItemSpellLevels;

    // Scaling currently applied to a player's gear
    struct TimewalkInfo : public DataMap::Base
    {
        TimewalkRegion region = REGION_NONE;
        uint8 level = 0;          // level the player counts as against creatures
        uint8 realLevel = 0;      // player level when this scaling was applied (for rating conversion)
        uint32 itemLevel = 0;     // region baseline item level
        float compression = 1.0f;

        bool IsActive() const { return region != REGION_NONE; }

        bool SameScaling(TimewalkInfo const& other) const
        {
            return region == other.region && level == other.level && realLevel == other.realLevel
                && itemLevel == other.itemLevel && compression == other.compression;
        }
    };

    TimewalkInfo const* GetActiveInfo(Player const* player)
    {
        TimewalkInfo const* info = player->CustomData.Get<TimewalkInfo>(DATA_KEY);
        return (info && info->IsActive()) ? info : nullptr;
    }

    // Epic stat budget of an item level (RandPropPoints.dbc, first slot class), interpolated
    float StatBudget(float itemLevel)
    {
        auto points = [](uint32 level) -> float
        {
            RandomPropertiesPointsEntry const* entry = sRandomPropertiesPointsStore.LookupEntry(level);
            return entry ? float(entry->EpicPropertiesPoints[0]) : 0.0f;
        };

        uint32 const low = uint32(itemLevel);
        float const lowPoints = points(low);
        float const highPoints = points(low + 1);
        if (highPoints <= 0.0f)
            return lowPoints;

        return lowPoints + (highPoints - lowPoints) * (itemLevel - float(low));
    }

    // Multiplier for the stats of an item of this item level under this scaling
    float ItemRatio(TimewalkInfo const* info, uint32 itemLevel)
    {
        if (!info || itemLevel <= info->itemLevel)
            return 1.0f;

        float const actual = StatBudget(float(itemLevel));
        if (actual <= 0.0f)
            return 1.0f;

        float const effective = float(info->itemLevel) + float(itemLevel - info->itemLevel) * info->compression;
        float const ratio = StatBudget(effective) / actual;
        return (ratio > 0.0f && ratio < 1.0f) ? ratio : 1.0f;
    }

    int32 CombatRatingForItemMod(uint32 statType)
    {
        switch (statType)
        {
            case ITEM_MOD_DEFENSE_SKILL_RATING:     return CR_DEFENSE_SKILL;
            case ITEM_MOD_DODGE_RATING:             return CR_DODGE;
            case ITEM_MOD_PARRY_RATING:             return CR_PARRY;
            case ITEM_MOD_BLOCK_RATING:             return CR_BLOCK;
            case ITEM_MOD_HIT_MELEE_RATING:
            case ITEM_MOD_HIT_RATING:               return CR_HIT_MELEE;
            case ITEM_MOD_HIT_RANGED_RATING:        return CR_HIT_RANGED;
            case ITEM_MOD_HIT_SPELL_RATING:         return CR_HIT_SPELL;
            case ITEM_MOD_CRIT_MELEE_RATING:
            case ITEM_MOD_CRIT_RATING:              return CR_CRIT_MELEE;
            case ITEM_MOD_CRIT_RANGED_RATING:       return CR_CRIT_RANGED;
            case ITEM_MOD_CRIT_SPELL_RATING:        return CR_CRIT_SPELL;
            case ITEM_MOD_HIT_TAKEN_MELEE_RATING:
            case ITEM_MOD_HIT_TAKEN_RATING:         return CR_HIT_TAKEN_MELEE;
            case ITEM_MOD_HIT_TAKEN_RANGED_RATING:  return CR_HIT_TAKEN_RANGED;
            case ITEM_MOD_HIT_TAKEN_SPELL_RATING:   return CR_HIT_TAKEN_SPELL;
            case ITEM_MOD_CRIT_TAKEN_MELEE_RATING:
            case ITEM_MOD_CRIT_TAKEN_RATING:
            case ITEM_MOD_RESILIENCE_RATING:        return CR_CRIT_TAKEN_MELEE;
            case ITEM_MOD_CRIT_TAKEN_RANGED_RATING: return CR_CRIT_TAKEN_RANGED;
            case ITEM_MOD_CRIT_TAKEN_SPELL_RATING:  return CR_CRIT_TAKEN_SPELL;
            case ITEM_MOD_HASTE_MELEE_RATING:
            case ITEM_MOD_HASTE_RATING:             return CR_HASTE_MELEE;
            case ITEM_MOD_HASTE_RANGED_RATING:      return CR_HASTE_RANGED;
            case ITEM_MOD_HASTE_SPELL_RATING:       return CR_HASTE_SPELL;
            case ITEM_MOD_EXPERTISE_RATING:         return CR_EXPERTISE;
            case ITEM_MOD_ARMOR_PENETRATION_RATING: return CR_ARMOR_PENETRATION;
            default:                                return -1;
        }
    }

    int32 FirstCombatRatingInMask(int32 mask)
    {
        for (int32 cr = 0; cr < MAX_COMBAT_RATING; ++cr)
            if (mask & (1 << cr))
                return cr;
        return -1;
    }

    // A rating counts for (rating / gtCombatRatings[level]) percent. Multiplying it by
    // gt[realLevel] / gt[capLevel] makes it give the percentage it would at the cap level.
    float RatingFactor(TimewalkInfo const* info, int32 combatRating)
    {
        if (!info || combatRating < 0)
            return 1.0f;

        auto ratingPerPercent = [combatRating](uint8 level) -> float
        {
            level = std::clamp<uint8>(level, 1, GT_MAX_LEVEL);
            GtCombatRatingsEntry const* entry = sGtCombatRatingsStore.LookupEntry(uint32(combatRating) * GT_MAX_LEVEL + level - 1);
            return entry ? entry->ratio : 0.0f;
        };

        float const real = ratingPerPercent(info->realLevel);
        float const capped = ratingPerPercent(info->level);
        return (real > 0.0f && capped > 0.0f) ? real / capped : 1.0f;
    }

    int32 ScaleItemStat(TimewalkInfo const* info, uint32 itemLevel, uint32 statType, int32 value)
    {
        float const factor = ItemRatio(info, itemLevel) * RatingFactor(info, CombatRatingForItemMod(statType));
        if (factor == 1.0f)
            return value;
        return int32(std::lround(double(value) * factor));
    }

    uint32 ItemLevelInSlot(Player const* player, uint8 slot)
    {
        Item const* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        return item ? item->GetTemplate()->ItemLevel : 0;
    }

    // Which scaling should apply to this player right now
    TimewalkInfo DesiredScaling(Player* player)
    {
        TimewalkInfo wanted;

        if (!sTimewalkConfig.enable || !player->IsInWorld())
            return wanted;

        if (player->GetPlayerSetting(SETTING_SOURCE, SETTING_OPT_OUT).value)
            return wanted;

        Map const* map = player->GetMap();
        if (!map || map->Instanceable())
            return wanted;

        TimewalkRegion region;
        switch (player->GetMapId())
        {
            case MAP_EASTERN_KINGDOMS:
            case MAP_KALIMDOR:
                region = REGION_AZEROTH;
                break;
            case MAP_OUTLAND:
                region = AzerothZonesOnOutlandMap.count(player->GetZoneId()) ? REGION_AZEROTH : REGION_OUTLAND;
                break;
            default:
                return wanted;
        }

        uint8 const cap = region == REGION_AZEROTH ? sTimewalkConfig.azerothLevel : sTimewalkConfig.outlandLevel;
        if (player->GetLevel() <= cap)
            return wanted;

        wanted.region = region;
        wanted.level = cap;
        wanted.realLevel = player->GetLevel();
        wanted.itemLevel = region == REGION_AZEROTH ? sTimewalkConfig.azerothItemLevel : sTimewalkConfig.outlandItemLevel;
        wanted.compression = sTimewalkConfig.compression;
        return wanted;
    }

    bool IsScalableItemAura(AuraType type)
    {
        switch (type)
        {
            case SPELL_AURA_MOD_STAT:
            case SPELL_AURA_MOD_ATTACK_POWER:
            case SPELL_AURA_MOD_RANGED_ATTACK_POWER:
            case SPELL_AURA_MOD_RATING:
            case SPELL_AURA_MOD_DAMAGE_DONE:
            case SPELL_AURA_MOD_HEALING_DONE:
            case SPELL_AURA_MOD_RESISTANCE:
            case SPELL_AURA_MOD_INCREASE_HEALTH:
            case SPELL_AURA_MOD_POWER_REGEN:
            case SPELL_AURA_MOD_TARGET_RESISTANCE:
            case SPELL_AURA_SCHOOL_ABSORB:
                return true;
            default:
                return false;
        }
    }

    // Scale a buff the player got from one of their own items (trinket use/proc, equip effect,
    // weapon enchant proc) by the ratio of that item. Always computed from the unscaled amount,
    // so calling it again (refresh, region change) never compounds.
    void ScaleItemAura(Player* player, Aura* aura)
    {
        if (!sTimewalkConfig.scaleItemSpells || !aura)
            return;

        ObjectGuid const itemGuid = aura->GetCastItemGUID();
        if (!itemGuid || aura->GetCasterGUID() != player->GetGUID())
            return;

        TimewalkInfo const* info = GetActiveInfo(player);
        Item const* item = player->GetItemByGuid(itemGuid);
        float const ratio = (info && item) ? ItemRatio(info, item->GetTemplate()->ItemLevel) : 1.0f;

        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            AuraEffect* effect = aura->GetEffect(i);
            if (!effect || !IsScalableItemAura(effect->GetAuraType()))
                continue;

            float factor = ratio;
            if (effect->GetAuraType() == SPELL_AURA_MOD_RATING)
                factor *= RatingFactor(info, FirstCombatRatingInMask(effect->GetMiscValue()));

            int32 const unscaled = effect->CalculateAmount(player);
            int32 const wanted = factor == 1.0f ? unscaled : int32(std::lround(double(unscaled) * factor));
            if (wanted != effect->GetAmount())
                effect->ChangeAmount(wanted);
        }
    }

    void RescaleItemAuras(Player* player)
    {
        std::vector<Aura*> itemAuras;
        for (auto const& [spellId, application] : player->GetAppliedAuras())
        {
            Aura* aura = application->GetBase();
            if (aura->GetCastItemGUID() && std::find(itemAuras.begin(), itemAuras.end(), aura) == itemAuras.end())
                itemAuras.push_back(aura);
        }

        for (Aura* aura : itemAuras)
            ScaleItemAura(player, aura);
    }

    // Ratio for damage/healing done by a spell that comes from an item
    float ItemSpellRatio(Player const* player, TimewalkInfo const* info, SpellInfo const* spellInfo)
    {
        if (!sTimewalkConfig.scaleItemSpells || !info || !spellInfo)
            return 1.0f;

        auto itr = sItemSpellLevels.find(spellInfo->Id);
        if (itr == sItemSpellLevels.end())
            return 1.0f;

        uint32 itemLevel = itr->second;
        if (itemLevel == ITEM_LEVEL_FROM_MAIN_HAND)
            itemLevel = ItemLevelInSlot(player, EQUIPMENT_SLOT_MAINHAND);

        return ItemRatio(info, itemLevel);
    }

    void AddItemSpell(uint32 spellId, uint32 itemLevel, uint8 depth = 0)
    {
        if (!spellId || depth > 2)
            return;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            return;

        auto [itr, inserted] = sItemSpellLevels.emplace(spellId, itemLevel);
        if (!inserted)
        {
            // A spell shared by several items uses the lowest item level, so low level items are never weakened
            if (itemLevel >= itr->second)
                return;
            itr->second = itemLevel;
        }

        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            AddItemSpell(spellInfo->Effects[i].TriggerSpell, itemLevel, depth + 1);
    }

    void BuildItemSpellLevels()
    {
        sItemSpellLevels.clear();

        for (auto const& [entry, proto] : *sObjectMgr->GetItemTemplateStore())
            for (auto const& itemSpell : proto.Spells)
                if (itemSpell.SpellId > 0)
                    AddItemSpell(uint32(itemSpell.SpellId), proto.ItemLevel);

        for (uint32 i = 0; i < sSpellItemEnchantmentStore.GetNumRows(); ++i)
        {
            SpellItemEnchantmentEntry const* enchant = sSpellItemEnchantmentStore.LookupEntry(i);
            if (!enchant)
                continue;

            for (uint8 k = 0; k < MAX_SPELL_ITEM_ENCHANTMENT_EFFECTS; ++k)
                if (enchant->type[k] == ITEM_ENCHANTMENT_TYPE_COMBAT_SPELL || enchant->type[k] == ITEM_ENCHANTMENT_TYPE_USE_SPELL)
                    AddItemSpell(enchant->spellid[k], ITEM_LEVEL_FROM_MAIN_HAND);
        }

        LOG_INFO("module", "mod-timewalking: {} item spells registered for scaling.", sItemSpellLevels.size());
    }

    // ---------------------------------------------------------------------------------------------
    // Spell rank scaling: a class spell rank learned above the region's level is brought down to the
    // highest rank of the same spell available at that level.

    enum class RankEffectKind : uint8
    {
        Direct,   // direct damage / heal / leech
        Periodic, // damage or heal over time
        Absorb    // absorb shield
    };

    bool EffectMatches(SpellEffectInfo const& effect, RankEffectKind kind)
    {
        switch (kind)
        {
            case RankEffectKind::Direct:
                return effect.Effect == SPELL_EFFECT_SCHOOL_DAMAGE || effect.Effect == SPELL_EFFECT_HEAL || effect.Effect == SPELL_EFFECT_HEALTH_LEECH;
            case RankEffectKind::Periodic:
                return effect.Effect == SPELL_EFFECT_APPLY_AURA &&
                    (effect.ApplyAuraName == SPELL_AURA_PERIODIC_DAMAGE || effect.ApplyAuraName == SPELL_AURA_PERIODIC_HEAL || effect.ApplyAuraName == SPELL_AURA_PERIODIC_LEECH);
            case RankEffectKind::Absorb:
                return effect.Effect == SPELL_EFFECT_APPLY_AURA && effect.ApplyAuraName == SPELL_AURA_SCHOOL_ABSORB;
        }
        return false;
    }

    bool IsRankScaledEffect(SpellEffectInfo const& effect)
    {
        return EffectMatches(effect, RankEffectKind::Direct) || EffectMatches(effect, RankEffectKind::Periodic) || EffectMatches(effect, RankEffectKind::Absorb);
    }

    // Average base value of an effect: BasePoints + 1..DieSides
    float EffectBase(SpellEffectInfo const& effect)
    {
        return float(effect.BasePoints) + (effect.DieSides > 0 ? float(effect.DieSides + 1) / 2.0f : 0.0f);
    }

    struct SpellRankData
    {
        float realBase[MAX_SPELL_EFFECTS] = {};
        float capBase[2][MAX_SPELL_EFFECTS] = {}; // [0] = Azeroth level, [1] = Outland level
    };

    std::unordered_map<uint32, SpellRankData> sSpellRankData;
    float sSpellGrowthPerLevel = 0.0f;  // median log growth of base values per level between ranks

    bool IsClassSpell(SpellInfo const* spellInfo)
    {
        return spellInfo && spellInfo->SpellFamilyName != SPELLFAMILY_GENERIC;
    }

    // How fast ranked class spells grow per level, measured from consecutive ranks (levels 20+)
    void MeasureSpellGrowth()
    {
        std::vector<float> rates;
        for (uint32 id = 0; id < sSpellMgr->GetSpellInfoStoreSize(); ++id)
        {
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(id);
            if (!IsClassSpell(spellInfo) || !spellInfo->IsRanked())
                continue;

            SpellInfo const* prev = spellInfo->GetPrevRankSpell();
            if (!prev || prev->SpellLevel < 20 || spellInfo->SpellLevel <= prev->SpellLevel)
                continue;

            for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            {
                SpellEffectInfo const& effect = spellInfo->Effects[i];
                if (!IsRankScaledEffect(effect) || effect.Effect != prev->Effects[i].Effect)
                    continue;

                float const low = EffectBase(prev->Effects[i]);
                float const high = EffectBase(effect);
                if (low > 0.0f && high > low)
                {
                    rates.push_back(std::log(high / low) / float(spellInfo->SpellLevel - prev->SpellLevel));
                    break;
                }
            }
        }

        if (rates.empty())
        {
            sSpellGrowthPerLevel = 0.0f;
            return;
        }

        std::nth_element(rates.begin(), rates.begin() + rates.size() / 2, rates.end());
        sSpellGrowthPerLevel = rates[rates.size() / 2];
    }

    float LevelFallbackFactor(uint32 levelsAbove)
    {
        if (sTimewalkConfig.spellLevelFallback > 0.0f)
            return std::min(1.0f, sTimewalkConfig.spellLevelFallback);
        return std::exp(-sSpellGrowthPerLevel * float(levelsAbove));
    }

    void BuildSpellRankData()
    {
        sSpellRankData.clear();
        MeasureSpellGrowth();

        uint8 const caps[2] = { sTimewalkConfig.azerothLevel, sTimewalkConfig.outlandLevel };

        for (uint32 id = 0; id < sSpellMgr->GetSpellInfoStoreSize(); ++id)
        {
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(id);
            if (!IsClassSpell(spellInfo))
                continue;

            SpellRankData data;
            bool reduced = false;

            for (uint8 c = 0; c < 2; ++c)
            {
                // Highest rank of this spell learnable at the cap level (nullptr: none)
                SpellInfo const* capRank = spellInfo;
                while (capRank && capRank->SpellLevel > caps[c])
                    capRank = capRank->GetPrevRankSpell();

                for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
                {
                    SpellEffectInfo const& effect = spellInfo->Effects[i];
                    if (!IsRankScaledEffect(effect))
                        continue;

                    float const real = EffectBase(effect);
                    float capped = real;
                    if (real > 0.0f && spellInfo->SpellLevel > caps[c])
                    {
                        if (capRank)
                            capped = capRank->Effects[i].Effect == effect.Effect ? EffectBase(capRank->Effects[i]) : real;
                        else
                            capped = real * LevelFallbackFactor(spellInfo->SpellLevel - caps[c]);
                    }

                    data.realBase[i] = real;
                    data.capBase[c][i] = std::max(0.0f, capped);
                    if (capped < real)
                        reduced = true;
                }
            }

            if (reduced)
                sSpellRankData.emplace(id, data);
        }

        LOG_INFO("module", "mod-timewalking: {} class spell ranks registered for scaling (spells grow ~{:.1f}% per level).",
            sSpellRankData.size(), (std::exp(sSpellGrowthPerLevel) - 1.0f) * 100.0f);
    }

    bool IsHealingKind(SpellInfo const* spellInfo, RankEffectKind kind)
    {
        if (kind == RankEffectKind::Absorb)
            return true;

        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            SpellEffectInfo const& effect = spellInfo->Effects[i];
            if (!EffectMatches(effect, kind))
                continue;
            return effect.Effect == SPELL_EFFECT_HEAL || effect.ApplyAuraName == SPELL_AURA_PERIODIC_HEAL;
        }
        return false;
    }

    // Estimate of what the caster's spell power / attack power adds to one hit or tick
    float CasterBonusEstimate(Player* player, SpellInfo const* spellInfo, RankEffectKind kind)
    {
        bool const periodic = kind == RankEffectKind::Periodic;
        bool const healing = IsHealingKind(spellInfo, kind);
        SpellSchoolMask const schoolMask = spellInfo->GetSchoolMask();

        float const power = float(healing ? player->SpellBaseHealingBonusDone(schoolMask) : player->SpellBaseDamageBonusDone(schoolMask));

        float coefficient = -1.0f;
        float apCoefficient = -1.0f;
        if (SpellBonusEntry const* bonus = sSpellMgr->GetSpellBonusData(spellInfo->Id))
        {
            coefficient = periodic ? bonus->dot_damage : bonus->direct_damage;
            apCoefficient = periodic ? bonus->ap_dot_bonus : bonus->ap_bonus;
        }

        if (coefficient < 0.0f)
            coefficient = player->CalculateDefaultCoefficient(spellInfo, periodic ? DOT : (healing ? HEAL : SPELL_DIRECT_DAMAGE));

        float estimate = std::max(0.0f, power * coefficient);
        if (apCoefficient > 0.0f)
            estimate += apCoefficient * player->GetTotalAttackPowerValue(spellInfo->DmgClass == SPELL_DAMAGE_CLASS_RANGED ? RANGED_ATTACK : BASE_ATTACK);

        return estimate;
    }

    // (capped rank base + bonus) / (real rank base + bonus): shrinks only the base value; talents and
    // crits multiply both parts equally, so they cancel out of the ratio.
    float SpellRankFactor(Player* player, TimewalkInfo const* info, SpellInfo const* spellInfo, RankEffectKind kind)
    {
        if (!sTimewalkConfig.scaleSpellRanks || !info || !spellInfo)
            return 1.0f;

        auto itr = sSpellRankData.find(spellInfo->Id);
        if (itr == sSpellRankData.end())
            return 1.0f;

        uint8 const capIndex = info->region == REGION_AZEROTH ? 0 : 1;
        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            if (!EffectMatches(spellInfo->Effects[i], kind))
                continue;

            float const real = itr->second.realBase[i];
            float const capped = itr->second.capBase[capIndex][i];
            if (real <= 0.0f || capped >= real)
                return 1.0f;

            float const bonus = CasterBonusEstimate(player, spellInfo, kind);
            return std::clamp((capped + bonus) / (real + bonus), 0.0f, 1.0f);
        }

        return 1.0f;
    }

    RankEffectKind HealKind(SpellInfo const* spellInfo)
    {
        if (spellInfo)
            for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
                if (spellInfo->Effects[i].Effect == SPELL_EFFECT_HEAL)
                    return RankEffectKind::Direct;
        return RankEffectKind::Periodic;
    }

    // Absorb shields cast by a scaled player (e.g. Power Word: Shield). Computed from the unscaled
    // amount, so re-applying never compounds.
    void ScaleAbsorbByRank(Aura* aura)
    {
        if (!sTimewalkConfig.scaleSpellRanks || !sSpellRankData.count(aura->GetId()))
            return;

        Unit* caster = aura->GetCaster();
        Player* player = caster ? caster->ToPlayer() : nullptr;
        TimewalkInfo const* info = player ? GetActiveInfo(player) : nullptr;
        if (!info)
            return;

        float const factor = SpellRankFactor(player, info, aura->GetSpellInfo(), RankEffectKind::Absorb);
        if (factor >= 1.0f)
            return;

        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
        {
            AuraEffect* effect = aura->GetEffect(i);
            if (!effect || effect->GetAuraType() != SPELL_AURA_SCHOOL_ABSORB)
                continue;

            int32 const wanted = int32(std::lround(double(effect->CalculateAmount(caster)) * factor));
            if (wanted != effect->GetAmount())
                effect->ChangeAmount(wanted);
        }
    }

    void UpdateDebuff(Player* player, bool active)
    {
        uint32 const spellId = sTimewalkConfig.debuffSpellId;
        if (!spellId || !sSpellMgr->GetSpellInfo(spellId))
            return;

        if (!active)
        {
            player->RemoveAurasDueToSpell(spellId);
            return;
        }

        if (!player->IsAlive() || player->HasAura(spellId))
            return;

        if (Aura* aura = player->AddAura(spellId, player))
        {
            aura->SetMaxDuration(-1);
            aura->SetDuration(-1);
        }
    }

    // Bring the player's scaling in line with where they are. Gear bonuses are removed with the
    // old scaling and re-applied with the new one, so stats never drift.
    void Retarget(Player* player)
    {
        if (!player || !player->IsInWorld())
            return;

        TimewalkInfo* info = player->CustomData.GetDefault<TimewalkInfo>(DATA_KEY);
        TimewalkInfo const wanted = DesiredScaling(player);

        if (!info->SameScaling(wanted))
        {
            player->_RemoveAllItemMods();

            info->region = wanted.region;
            info->level = wanted.level;
            info->realLevel = wanted.realLevel;
            info->itemLevel = wanted.itemLevel;
            info->compression = wanted.compression;

            player->_ApplyAllItemMods();
            RescaleItemAuras(player);
        }

        UpdateDebuff(player, info->IsActive());
    }

    bool IsHostileCreature(Unit const* unit)
    {
        return unit && unit->IsCreature() && !unit->IsControlledByPlayer();
    }

    // Damage from the player's real-level base health that gear scaling cannot remove
    float HealthCompensation(Player const* player, TimewalkInfo const* info)
    {
        if (!sTimewalkConfig.healthCompensation)
            return 1.0f;

        PlayerClassLevelInfo capLevelInfo;
        sObjectMgr->GetPlayerClassLevelInfo(player->getClass(), info->level, &capLevelInfo);

        float const maxHealth = float(player->GetMaxHealth());
        float const baseHealth = float(player->GetCreateHealth());
        float const capBaseHealth = float(capLevelInfo.basehealth);
        if (capBaseHealth <= 0.0f || baseHealth <= capBaseHealth || maxHealth <= baseHealth)
            return 1.0f;

        return maxHealth / (maxHealth - baseHealth + capBaseHealth);
    }

    Player const* ScaledOwner(Unit const* unit)
    {
        if (!unit || unit->IsPlayer() || !unit->IsControlledByPlayer())
            return nullptr;

        Player const* owner = unit->GetCharmerOrOwnerPlayerOrPlayerItself();
        return (owner && GetActiveInfo(owner)) ? owner : nullptr;
    }

    float DamageFactor(Unit const* victim, Unit* attacker, SpellInfo const* spellInfo, RankEffectKind kind)
    {
        if (!sTimewalkConfig.enable || !victim || !attacker)
            return 1.0f;

        float factor = 1.0f;

        if (IsHostileCreature(victim))
        {
            if (Player* player = attacker->ToPlayer())
            {
                if (TimewalkInfo const* info = GetActiveInfo(player))
                    factor *= sTimewalkConfig.damageDone * ItemSpellRatio(player, info, spellInfo)
                        * SpellRankFactor(player, info, spellInfo, kind);
            }
            else if (ScaledOwner(attacker))
                factor *= sTimewalkConfig.petDamageDone;
        }

        if (IsHostileCreature(attacker))
        {
            if (Player const* player = victim->ToPlayer())
            {
                if (TimewalkInfo const* info = GetActiveInfo(player))
                    factor *= sTimewalkConfig.damageTaken * HealthCompensation(player, info);
            }
            else if (ScaledOwner(victim))
                factor *= sTimewalkConfig.petDamageTaken;
        }

        return factor;
    }

    uint32 ScaleAmount(uint32 amount, float factor)
    {
        if (!amount || factor == 1.0f)
            return amount;
        return std::max<uint32>(1, uint32(std::lround(double(amount) * factor)));
    }

    bool IsPeriodicHeal(SpellInfo const* spellInfo)
    {
        if (!spellInfo)
            return false;

        for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            if (spellInfo->Effects[i].Effect == SPELL_EFFECT_APPLY_AURA &&
                (spellInfo->Effects[i].ApplyAuraName == SPELL_AURA_PERIODIC_HEAL || spellInfo->Effects[i].ApplyAuraName == SPELL_AURA_OBS_MOD_HEALTH))
                return true;

        return false;
    }

    void LoadTimewalkConfig()
    {
        TimewalkConfig& c = sTimewalkConfig;
        c.enable             = sConfigMgr->GetOption<bool>("Timewalking.Enable", true);
        c.azerothLevel       = uint8(sConfigMgr->GetOption<uint32>("Timewalking.Azeroth.Level", 60));
        c.outlandLevel       = uint8(sConfigMgr->GetOption<uint32>("Timewalking.Outland.Level", 70));
        c.azerothItemLevel   = sConfigMgr->GetOption<uint32>("Timewalking.Azeroth.ItemLevel", 92);
        c.outlandItemLevel   = sConfigMgr->GetOption<uint32>("Timewalking.Outland.ItemLevel", 164);
        c.compression        = std::clamp(sConfigMgr->GetOption<float>("Timewalking.ItemLevelCompression", 0.04f), 0.0f, 1.0f);
        c.scaleItemSpells    = sConfigMgr->GetOption<bool>("Timewalking.ScaleItemSpells", true);
        c.scaleSpellRanks    = sConfigMgr->GetOption<bool>("Timewalking.ScaleSpellRanks", true);
        c.spellLevelFallback = std::max(0.0f, sConfigMgr->GetOption<float>("Timewalking.SpellLevelFallback", 0.0f));
        c.healthCompensation = sConfigMgr->GetOption<bool>("Timewalking.HealthCompensation", true);
        c.damageDone         = sConfigMgr->GetOption<float>("Timewalking.DamageDone", 1.0f);
        c.damageTaken        = sConfigMgr->GetOption<float>("Timewalking.DamageTaken", 1.0f);
        c.healingDone        = sConfigMgr->GetOption<float>("Timewalking.HealingDone", 1.0f);
        c.petDamageDone      = sConfigMgr->GetOption<float>("Timewalking.PetDamageDone", 0.5f);
        c.petDamageTaken     = sConfigMgr->GetOption<float>("Timewalking.PetDamageTaken", 1.5f);
        c.debuffSpellId      = sConfigMgr->GetOption<uint32>("Timewalking.DebuffSpellId", 4368);
    }

    char const* RegionName(TimewalkRegion region)
    {
        switch (region)
        {
            case REGION_AZEROTH: return "Azeroth";
            case REGION_OUTLAND: return "Outland";
            default:             return "";
        }
    }
}

class TimewalkingPlayerScript : public PlayerScript
{
public:
    TimewalkingPlayerScript() : PlayerScript("TimewalkingPlayerScript",
    {
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_UPDATE_ZONE,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ON_LEVEL_CHANGED,
        PLAYERHOOK_ON_PLAYER_RESURRECT,
        PLAYERHOOK_ON_GET_LEVEL_FOR_TARGET,
        PLAYERHOOK_ON_APPLY_ITEM_MODS_BEFORE,
        PLAYERHOOK_ON_APPLY_ENCHANTMENT_ITEM_MODS_BEFORE,
        PLAYERHOOK_ON_APPLY_WEAPON_DAMAGE,
        PLAYERHOOK_ON_APPLY_ITEM_ARMOR_BEFORE
    }) { }

    void OnPlayerLogin(Player* player) override { Retarget(player); }
    void OnPlayerUpdateZone(Player* player, uint32 /*newZone*/, uint32 /*newArea*/) override { Retarget(player); }
    void OnPlayerMapChanged(Player* player) override { Retarget(player); }
    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override { Retarget(player); }

    void OnPlayerResurrect(Player* player, float /*restorePercent*/, bool& /*applySickness*/) override
    {
        // Death removes the debuff; the scaling itself is untouched
        UpdateDebuff(player, GetActiveInfo(player) != nullptr);
    }

    void OnPlayerGetLevelForTarget(Player const* player, WorldObject const* target, uint8& level) override
    {
        Unit const* unit = target->ToUnit();
        if (!IsHostileCreature(unit))
            return;

        if (TimewalkInfo const* info = GetActiveInfo(player))
            level = std::min(level, info->level);
    }

    void OnPlayerApplyItemModsBefore(Player* player, uint8 slot, bool /*apply*/, uint8 /*itemProtoStatNumber*/, uint32 statType, int32& val) override
    {
        if (TimewalkInfo const* info = GetActiveInfo(player))
            val = ScaleItemStat(info, ItemLevelInSlot(player, slot), statType, val);
    }

    void OnPlayerApplyEnchantmentItemModsBefore(Player* player, Item* item, EnchantmentSlot /*slot*/, bool /*apply*/, uint32 statType, uint32& amount) override
    {
        if (TimewalkInfo const* info = GetActiveInfo(player))
            amount = uint32(std::max<int32>(0, ScaleItemStat(info, item ? item->GetTemplate()->ItemLevel : 0, statType, int32(amount))));
    }

    void OnPlayerApplyWeaponDamage(Player* player, uint8 /*slot*/, ItemTemplate const* proto, float& minDamage, float& maxDamage, uint8 /*damageIndex*/) override
    {
        if (TimewalkInfo const* info = GetActiveInfo(player))
        {
            float const ratio = ItemRatio(info, proto->ItemLevel);
            minDamage *= ratio;
            maxDamage *= ratio;
        }
    }

    void OnPlayerApplyItemArmorBefore(Player* player, ItemTemplate const* proto, uint8 /*slot*/, bool /*apply*/, uint32& armor) override
    {
        if (TimewalkInfo const* info = GetActiveInfo(player))
            armor = uint32(std::lround(double(armor) * ItemRatio(info, proto->ItemLevel)));
    }
};

class TimewalkingUnitScript : public UnitScript
{
public:
    TimewalkingUnitScript() : UnitScript("TimewalkingUnitScript", true,
    {
        UNITHOOK_MODIFY_MELEE_DAMAGE,
        UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN,
        UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK,
        UNITHOOK_MODIFY_HEAL_RECEIVED,
        UNITHOOK_ON_AURA_APPLY
    }) { }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        damage = ScaleAmount(damage, DamageFactor(target, attacker, nullptr, RankEffectKind::Direct));
    }

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spellInfo) override
    {
        if (damage > 0)
            damage = int32(ScaleAmount(uint32(damage), DamageFactor(target, attacker, spellInfo, RankEffectKind::Direct)));
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spellInfo) override
    {
        // Periodic heals also pass through here; they are handled in ModifyHealReceived
        if (IsPeriodicHeal(spellInfo))
            return;

        damage = ScaleAmount(damage, DamageFactor(target, attacker, spellInfo, RankEffectKind::Periodic));
    }

    void ModifyHealReceived(Unit* /*target*/, Unit* healer, uint32& heal, SpellInfo const* spellInfo) override
    {
        if (!sTimewalkConfig.enable || !healer)
            return;

        Player* player = healer->ToPlayer();
        if (!player)
            return;

        if (TimewalkInfo const* info = GetActiveInfo(player))
            heal = ScaleAmount(heal, sTimewalkConfig.healingDone * ItemSpellRatio(player, info, spellInfo)
                * SpellRankFactor(player, info, spellInfo, HealKind(spellInfo)));
    }

    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        if (!aura)
            return;

        if (aura->GetCastItemGUID())
        {
            if (Player* player = unit->ToPlayer())
                ScaleItemAura(player, aura);
            return;
        }

        ScaleAbsorbByRank(aura);
    }
};

class TimewalkingWorldScript : public WorldScript
{
public:
    TimewalkingWorldScript() : WorldScript("TimewalkingWorldScript",
    {
        WORLDHOOK_ON_AFTER_CONFIG_LOAD,
        WORLDHOOK_ON_STARTUP
    }) { }

    void OnAfterConfigLoad(bool /*reload*/) override { LoadTimewalkConfig(); }
    void OnStartup() override
    {
        BuildItemSpellLevels();
        BuildSpellRankData();
    }
};

class TimewalkingCommandScript : public CommandScript
{
public:
    TimewalkingCommandScript() : CommandScript("TimewalkingCommandScript") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable timewalkTable =
        {
            { "on",  HandleTimewalkOn,     SEC_PLAYER, Console::No },
            { "off", HandleTimewalkOff,    SEC_PLAYER, Console::No },
            { "",    HandleTimewalkStatus, SEC_PLAYER, Console::No },
        };

        static ChatCommandTable commandTable =
        {
            { "timewalk", timewalkTable },
        };

        return commandTable;
    }

    static bool HandleTimewalkOn(ChatHandler* handler)
    {
        Player* player = handler->GetSession()->GetPlayer();
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_OPT_OUT, 0);
        Retarget(player);
        handler->SendSysMessage("Timewalking is on.");
        return HandleTimewalkStatus(handler);
    }

    static bool HandleTimewalkOff(ChatHandler* handler)
    {
        Player* player = handler->GetSession()->GetPlayer();
        player->UpdatePlayerSetting(SETTING_SOURCE, SETTING_OPT_OUT, 1);
        Retarget(player);
        handler->SendSysMessage("Timewalking is off: you fight at your full level everywhere. Use .timewalk on to turn it back on.");
        return true;
    }

    static bool HandleTimewalkStatus(ChatHandler* handler)
    {
        Player* player = handler->GetSession()->GetPlayer();

        if (!sTimewalkConfig.enable)
        {
            handler->SendSysMessage("Timewalking is disabled on this server.");
            return true;
        }

        if (player->GetPlayerSetting(SETTING_SOURCE, SETTING_OPT_OUT).value)
        {
            handler->SendSysMessage("Timewalking is off for this character. Use .timewalk on to turn it on.");
            return true;
        }

        if (TimewalkInfo const* info = GetActiveInfo(player))
            handler->PSendSysMessage("Timewalking: you are fighting as level {} in {} (gear above item level {} is compressed). Use .timewalk off to opt out.",
                uint32(info->level), RegionName(info->region), info->itemLevel);
        else
            handler->SendSysMessage("Timewalking is on, but you are not scaled here.");

        return true;
    }
};

void AddSC_timewalking()
{
    new TimewalkingPlayerScript();
    new TimewalkingUnitScript();
    new TimewalkingWorldScript();
    new TimewalkingCommandScript();
}
