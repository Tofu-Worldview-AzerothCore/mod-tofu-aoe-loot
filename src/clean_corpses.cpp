/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

// Tofu: clean corpses (AOELoot.CleanCorpses). A dead creature sparkles for a player only while it holds something that player can take, and quest copies a player has no more use for leave his loot. The core builds each player's loot list at the kill and never looks at it again, and it resends a corpse's sparkle only when someone closes its loot window.

#include "Config.h"
#include "Creature.h"
#include "Group.h"
#include "LootMgr.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "WorldSession.h"
#include <list>
#include <map>
#include <set>

namespace
{
    constexpr float SWEEP_RANGE = 100.0f;

    // Wait after the first trigger, so looting ten items at once gives one sweep.
    constexpr uint32 SWEEP_DELAY_MS = 200;

    std::string const SWEEP_KEY = "mod-aoe-loot.sweep";

    bool Enabled = false;

    struct SweepTimer : public DataMap::Base
    {
        uint32 Remaining = 0;
    };

    // Playerbots have no client, so nothing sparkles for them.
    bool HasClient(Player const* player)
    {
        return player->GetSession() && !player->GetSession()->IsHeadless();
    }

    void MarkOne(Player* player)
    {
        SweepTimer* timer = player->CustomData.GetDefault<SweepTimer>(SWEEP_KEY);
        if (!timer->Remaining)
            timer->Remaining = SWEEP_DELAY_MS;
    }

    // Something about the player's loot, bags, or quests changed: his corpses are looked at again, and so are those of the real players grouped with him on the same map (a bot's loot can empty a corpse for them).
    void Mark(Player* player)
    {
        if (!Enabled || !player->IsInWorld())
            return;

        if (HasClient(player))
            MarkOne(player);

        Group* group = player->GetGroup();
        if (!group)
            return;

        for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* member = itr->GetSource();
            if (member && member != player && HasClient(member) && member->IsInWorld() && member->FindMap() == player->FindMap())
                MarkOne(member);
        }
    }

    // Whether a quest in the player's log still lacks copies of the item. Same amounts as the core's Player::HasQuestForItem, without its raid group rule: a quest that only pauses in a raid still needs its items later.
    bool NeedsForQuest(Player* player, uint32 itemId)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemId);
        if (!proto)
            return false;

        uint32 const owned = player->GetItemCount(itemId, true);

        for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            uint32 const questId = player->GetQuestSlotQuestId(slot);
            if (!questId || player->GetQuestStatus(questId) != QUEST_STATUS_INCOMPLETE)
                continue;

            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            if (!quest)
                continue;

            for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
                if (quest->RequiredItemId[i] == itemId && owned < quest->RequiredItemCount[i])
                    return true;

            for (uint8 i = 0; i < QUEST_SOURCE_ITEM_IDS_COUNT; ++i)
            {
                if (quest->ItemDrop[i] != itemId)
                    continue;

                if (proto->MaxCount > 0 && owned < uint32(proto->MaxCount))
                    return true;

                if (owned < (quest->ItemDropQuantity[i] ? quest->ItemDropQuantity[i] : proto->GetMaxStackSize()))
                    return true;
            }
        }

        return false;
    }

    bool QuestUsesItem(uint32 questId, uint32 itemId)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            return false;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredItemId[i] == itemId)
                return true;

        for (uint8 i = 0; i < QUEST_SOURCE_ITEM_IDS_COUNT; ++i)
            if (quest->ItemDrop[i] == itemId)
                return true;

        return false;
    }

    // Some quest drops have no quest flag on their loot row and are gated by conditions instead (Flesh Giant Spine 44009). True when every way to pass the conditions asks for a quest that uses the item.
    bool IsGatedByItsQuest(LootItem const& row)
    {
        std::map<uint32, bool> gatedGroups;
        for (Condition const* condition : row.conditions)
        {
            bool& gated = gatedGroups[condition->ElseGroup];
            if ((condition->ConditionType == CONDITION_QUESTTAKEN || condition->ConditionType == CONDITION_QUESTSTATE) && !condition->NegativeCondition && QuestUsesItem(condition->ConditionValue1, row.itemid))
                gated = true;
        }

        if (gatedGroups.empty())
            return false;

        for (auto const& group : gatedGroups)
            if (!group.second)
                return false;

        return true;
    }

    // Whether the player has no more use for a quest copy, for good. Only quest copies are ever unneeded: an item without a quest gate, or a quest starter below its carry limit, stays.
    bool IsUnneeded(Player* player, LootItem const& row)
    {
        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(row.itemid);
        if (!proto || proto->HasFlagCu(ITEM_FLAGS_CU_IGNORE_QUEST_STATUS))
            return false;

        if (proto->StartQuest)
        {
            // A repeatable quest can want its starter again, so those copies are only hidden (LootItem::AllowedForPlayer), never removed.
            Quest const* quest = sObjectMgr->GetQuestTemplate(proto->StartQuest);
            if (quest && !quest->IsRepeatable() && !quest->IsDailyOrWeekly())
                if (player->GetQuestStatus(proto->StartQuest) != QUEST_STATUS_NONE || player->GetQuestRewardStatus(proto->StartQuest) || (proto->MaxCount > 0 && player->HasItemCount(row.itemid, proto->MaxCount, true)))
                    return true;
        }

        if (row.needs_quest || IsGatedByItsQuest(row))
            return !NeedsForQuest(player, row.itemid);

        return false;
    }

    // Rolls and master loot point at rows by index, and rolled rows belong to the roll.
    bool IsInRoll(LootItem const& row)
    {
        return row.is_blocked || row.rollWinnerGUID || row.follow_loot_rules;
    }

    void CountDown(Loot& loot)
    {
        if (loot.unlootedCount > 0)
            --loot.unlootedCount;
    }

    // Marks the unneeded entries of one of the core's per-player lists as looted. rows is the vector the entries point into. The client numbers quest entries by their place in the list, after all regular rows, and the others by their row.
    void PruneList(Creature* creature, QuestItemMap const& lists, std::vector<LootItem>& rows, bool isQuestList)
    {
        Loot& loot = creature->loot;

        for (auto const& [guid, entries] : lists)
        {
            if (!entries)
                continue;

            Player* player = ObjectAccessor::GetPlayer(*creature, guid);
            if (!player)
                continue;

            for (std::size_t position = 0; position < entries->size(); ++position)
            {
                QuestItem& entry = (*entries)[position];
                if (entry.is_looted || entry.index >= rows.size())
                    continue;

                LootItem& row = rows[entry.index];
                if (row.is_looted || IsInRoll(row))
                    continue;

                // The core lists quest rows for a master looter who may not take them, and does not count those. Shared rows outside the quest list have no looter set.
                if ((isQuestList || !row.freeforall) && !row.GetAllowedLooters().contains(guid))
                    continue;

                if (!IsUnneeded(player, row))
                    continue;

                entry.is_looted = true;

                if (player->GetLootGUID() == creature->GetGUID())
                    player->SendNotifyLootItemRemoved(uint8(isQuestList ? loot.items.size() + position : entry.index));

                // A shared row is counted once per player, a one-copy row once for everyone.
                if (row.freeforall)
                {
                    CountDown(loot);
                    continue;
                }

                bool wanted = false;
                for (auto const& [otherGuid, otherEntries] : lists)
                {
                    if (!otherEntries || !row.GetAllowedLooters().contains(otherGuid))
                        continue;

                    for (QuestItem const& other : *otherEntries)
                        if (other.index == entry.index && !other.is_looted)
                            wanted = true;
                }

                if (!wanted)
                {
                    row.is_looted = true;
                    CountDown(loot);
                }
            }
        }
    }

    // One-copy rows without conditions are open to everyone, so they go only when none of the players who could loot them at the kill has a use for them.
    void PrunePlainRows(Creature* creature)
    {
        Loot& loot = creature->loot;

        for (std::size_t index = 0; index < loot.items.size(); ++index)
        {
            LootItem& row = loot.items[index];
            if (row.is_looted || row.freeforall || !row.conditions.empty() || IsInRoll(row) || row.GetAllowedLooters().empty())
                continue;

            bool wanted = false;
            for (ObjectGuid const& guid : row.GetAllowedLooters())
            {
                Player* player = ObjectAccessor::GetPlayer(*creature, guid);
                if (!player || !IsUnneeded(player, row))
                {
                    wanted = true;
                    break;
                }
            }

            if (wanted)
                continue;

            row.is_looted = true;
            CountDown(loot);
            loot.NotifyItemRemoved(uint8(index));
        }
    }

    void Prune(Creature* creature)
    {
        if (creature->loot.loot_type == LOOT_SKINNING || creature->loot.loot_type == LOOT_PICKPOCKETING)
            return;

        PruneList(creature, creature->loot.GetPlayerQuestItems(), creature->loot.quest_items, true);
        PruneList(creature, creature->loot.GetPlayerFFAItems(), creature->loot.items, false);
        PruneList(creature, creature->loot.GetPlayerNonQuestNonFFAConditionalItems(), creature->loot.items, false);
        PrunePlainRows(creature);
    }

    bool IsBeingLooted(Creature* creature)
    {
        std::set<ObjectGuid> looters;
        for (QuestItemMap const* lists : { &creature->loot.GetPlayerQuestItems(), &creature->loot.GetPlayerFFAItems(), &creature->loot.GetPlayerNonQuestNonFFAConditionalItems() })
            for (auto const& list : *lists)
                looters.insert(list.first);

        for (LootItem const& row : creature->loot.items)
            looters.insert(row.GetAllowedLooters().begin(), row.GetAllowedLooters().end());

        for (ObjectGuid const& guid : looters)
            if (Player* player = ObjectAccessor::GetPlayer(*creature, guid))
                if (player->GetLootGUID() == creature->GetGUID())
                    return true;

        return false;
    }

    void Sweep(Player* player)
    {
        std::list<Creature*> corpses;
        player->GetDeadCreatureListInGrid(corpses, SWEEP_RANGE);

        for (Creature* creature : corpses)
        {
            if (!creature || creature->IsAlive() || !creature->HasDynamicFlag(UNIT_DYNFLAG_LOOTABLE))
                continue;

            Prune(creature);

            // Nothing left for anyone: the same steps as closing the window of an emptied corpse (WorldSession::DoLootRelease), so it can be skinned and decays sooner. While its window is open, closing it does this.
            if (creature->loot.isLooted() && creature->loot.loot_type != LOOT_SKINNING && !IsBeingLooted(creature))
            {
                creature->AllLootRemovedFromCorpse();
                creature->RemoveDynamicFlag(UNIT_DYNFLAG_LOOTABLE);
                creature->loot.clear();
                continue;
            }

            // Sends the corpse to everyone who sees it again; each client's sparkle is worked out below.
            creature->ForceValuesUpdateAtIndex(UNIT_DYNAMIC_FLAGS);
        }
    }

    // Whether the player can take a one-copy row under his group's loot method, as the core's loot window decides it (operator<< for LootView).
    bool GroupRulesAllow(Player* player, Loot const& loot, LootItem const& row)
    {
        Group const* group = player->GetGroup();
        if (!group || group->GetLootMethod() == FREE_FOR_ALL)
            return true;

        bool const isHisTurn = !loot.roundRobinPlayer || loot.roundRobinPlayer == player->GetGUID();
        if (group->GetLootMethod() == ROUND_ROBIN || row.is_underthreshold)
            return isHisTurn;

        if (group->GetLootMethod() == MASTER_LOOT)
            return group->GetMasterLooterGuid() == player->GetGUID();

        return true;
    }

    bool HasOpenEntry(Player* player, Loot const& loot, QuestItemMap const& lists, std::vector<LootItem> const& rows)
    {
        auto itr = lists.find(player->GetGUID());
        if (itr == lists.end() || !itr->second)
            return false;

        for (QuestItem const& entry : *itr->second)
        {
            if (entry.is_looted || entry.index >= rows.size())
                continue;

            LootItem const& row = rows[entry.index];
            if (row.is_looted || (row.rollWinnerGUID && row.rollWinnerGUID != player->GetGUID()))
                continue;

            if (row.AllowedForPlayer(player, loot.sourceWorldObjectGUID))
                return true;
        }

        return false;
    }

    bool HasSomethingFor(Player* player, Loot const& loot)
    {
        if (loot.gold || loot.loot_type == LOOT_SKINNING)
            return true;

        for (LootItem const& row : loot.items)
        {
            if (row.is_looted || row.freeforall || !row.conditions.empty() || !row.AllowedForPlayer(player, loot.sourceWorldObjectGUID))
                continue;

            if (row.rollWinnerGUID)
            {
                if (row.rollWinnerGUID == player->GetGUID())
                    return true;

                continue;
            }

            if (row.is_blocked || GroupRulesAllow(player, loot, row))
                return true;
        }

        return HasOpenEntry(player, loot, loot.GetPlayerQuestItems(), loot.quest_items) || HasOpenEntry(player, loot, loot.GetPlayerFFAItems(), loot.items) || HasOpenEntry(player, loot, loot.GetPlayerNonQuestNonFFAConditionalItems(), loot.items);
    }
}

class CleanCorpsesWorld : public WorldScript
{
public:
    CleanCorpsesWorld() : WorldScript("CleanCorpsesWorld", { WORLDHOOK_ON_AFTER_CONFIG_LOAD }) {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        Enabled = sConfigMgr->GetOption<bool>("AOELoot.CleanCorpses", false);
    }
};

class CleanCorpsesUnit : public UnitScript
{
public:
    CleanCorpsesUnit() : UnitScript("CleanCorpsesUnit", true, { UNITHOOK_ON_PATCH_VALUES_UPDATE }) {}

    // Runs for every unit update sent to every player, after the core wrote its own per-player flags into the packet. Only the packet changes: the creature's own flag stays, and bots read that one.
    void OnPatchValuesUpdate(Unit const* unit, ByteBuffer& buffer, BuildValuesCachePosPointers& positions, Player* target) override
    {
        if (!Enabled || positions.UnitDynamicFlagsPos < 0 || !unit->IsCreature() || unit->IsAlive() || !HasClient(target))
            return;

        uint32 const flags = buffer.read<uint32>(positions.UnitDynamicFlagsPos);
        if ((flags & UNIT_DYNFLAG_LOOTABLE) && !HasSomethingFor(target, unit->ToCreature()->loot))
            buffer.put<uint32>(positions.UnitDynamicFlagsPos, flags & ~UNIT_DYNFLAG_LOOTABLE);
    }
};

class CleanCorpsesPlayer : public PlayerScript
{
public:
    CleanCorpsesPlayer() : PlayerScript("CleanCorpsesPlayer", { PLAYERHOOK_ON_UPDATE, PLAYERHOOK_ON_BEFORE_SEND_LOOT, PLAYERHOOK_ON_STORE_NEW_ITEM, PLAYERHOOK_ON_LOOT_ITEM, PLAYERHOOK_ON_GROUP_ROLL_REWARD_ITEM, PLAYERHOOK_ON_PLAYER_QUEST_ACCEPT, PLAYERHOOK_ON_QUEST_ABANDON, PLAYERHOOK_ON_BEFORE_QUEST_COMPLETE, PLAYERHOOK_ON_PLAYER_COMPLETE_QUEST }) {}

    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        if (!Enabled || !HasClient(player))
            return;

        SweepTimer* timer = player->CustomData.Get<SweepTimer>(SWEEP_KEY);
        if (!timer || !timer->Remaining)
            return;

        if (timer->Remaining > diff)
        {
            timer->Remaining -= diff;
            return;
        }

        timer->Remaining = 0;

        if (player->IsInWorld())
            Sweep(player);
    }

    // The window about to open leaves out what is unneeded, and AoE loot has just emptied the corpses around it.
    void OnPlayerBeforeSendLoot(Player* player, ObjectGuid guid, Loot* /*loot*/) override
    {
        if (!Enabled || !guid.IsCreatureOrVehicle())
            return;

        if (Creature* creature = player->GetMap()->GetCreature(guid))
            if (!creature->IsAlive())
                Prune(creature);

        Mark(player);
    }

    void OnPlayerStoreNewItem(Player* player, Item* /*item*/, uint32 /*count*/) override { Mark(player); }
    void OnPlayerLootItem(Player* player, Item* /*item*/, uint32 /*count*/, ObjectGuid /*guid*/) override { Mark(player); }
    void OnPlayerGroupRollRewardItem(Player* player, Item* /*item*/, uint32 /*count*/, RollVote /*vote*/, Roll* /*roll*/) override { Mark(player); }
    void OnPlayerQuestAccept(Player* player, Quest const* /*quest*/) override { Mark(player); }
    void OnPlayerQuestAbandon(Player* player, uint32 /*questId*/) override { Mark(player); }
    void OnPlayerCompleteQuest(Player* player, Quest const* /*quest*/) override { Mark(player); }

    bool OnPlayerBeforeQuestComplete(Player* player, uint32 /*questId*/) override
    {
        Mark(player);
        return true;
    }
};

void AddSC_CleanCorpses()
{
    new CleanCorpsesWorld();
    new CleanCorpsesUnit();
    new CleanCorpsesPlayer();
}
