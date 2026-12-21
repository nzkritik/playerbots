
#include "playerbot/playerbot.h"
#include "UseMeetingStoneAction.h"
#include "playerbot/PlayerbotAIConfig.h"
#include "playerbot/ServerFacade.h"

#include "Grids/GridNotifiers.h"
#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"

#include "playerbot/strategy/values/PositionValue.h"
#include "Entities/Transports.h"

using namespace MaNGOS;

bool UseMeetingStoneAction::Execute(Event& event)
{
    Player* requester = event.getOwner() ? event.getOwner() : GetMaster();
    if (!requester)
        return false;

    WorldPacket p(event.getPacket());
    p.rpos(0);
    ObjectGuid guid;
    p >> guid;

	if (requester->GetSelectionGuid() && requester->GetSelectionGuid() != bot->GetObjectGuid())
		return false;

	if (!requester->GetSelectionGuid() && requester->GetGroup() != bot->GetGroup())
		return false;

    if (requester->IsBeingTeleported())
        return false;

    if (sServerFacade.IsInCombat(bot))
    {
        ai->TellPlayerNoFacing(requester, "I am in combat");
        return false;
    }

    Map* map = requester->GetMap();
    if (!map)
        return false;

    GameObject *gameObject = map->GetGameObject(guid);
    if (!gameObject)
        return false;

	const GameObjectInfo* goInfo = gameObject->GetGOInfo();
	if (!goInfo || goInfo->type != GAMEOBJECT_TYPE_SUMMONING_RITUAL)
        return false;

    return Teleport(requester, requester, bot);
}

class AnyGameObjectInObjectRangeCheck
{
public:
    AnyGameObjectInObjectRangeCheck(WorldObject const* obj, float range) : i_obj(obj), i_range(range) {}
    WorldObject const& GetFocusObject() const { return *i_obj; }
    bool operator()(GameObject* u)
    {
        if (u && i_obj->IsWithinDistInMap(u, i_range) && sServerFacade.isSpawned(u) && u->GetGOInfo())
            return true;

        return false;
    }

private:
    WorldObject const* i_obj;
    float i_range;
};

bool SummonAction::Execute(Event& event)
{
    Player* requester = event.getOwner() ? event.getOwner() : GetMaster();
    if (!requester || requester->IsBeingTeleported())
        return false;

    if (requester->GetSession()->GetSecurity() > SEC_PLAYER || sPlayerbotAIConfig.nonGmFreeSummon)
        return Teleport(requester, requester, bot);

    if(bot->GetMapId() == requester->GetMapId() && !WorldPosition(bot).canPathTo(requester, bot) && bot->GetDistance(requester) < sPlayerbotAIConfig.sightDistance) //We can't walk to requester so fine to short-range teleport.
        return Teleport(requester, requester, bot);

    if (bot->IsTaxiFlying())
        return false;

    if (SummonUsingGos(requester, requester, bot) || SummonUsingNpcs(requester, requester, bot))
    {
        ai->TellPlayerNoFacing(requester, BOT_TEXT("hello"));
        return true;
    }

    if (SummonUsingGos(requester, bot, requester) || SummonUsingNpcs(requester, bot, requester))
    {
        ai->TellPlayerNoFacing(requester, "Welcome!");
        return true;
    }

    return false;
}

bool SummonAction::SummonUsingGos(Player* requester, Player *summoner, Player *player)
{
    std::list<GameObject*> targets;
    AnyGameObjectInObjectRangeCheck u_check(summoner, sPlayerbotAIConfig.sightDistance);
    GameObjectListSearcher<AnyGameObjectInObjectRangeCheck> searcher(targets, u_check);
    Cell::VisitAllObjects((const WorldObject*)summoner, searcher, sPlayerbotAIConfig.sightDistance);

    for(std::list<GameObject*>::iterator tIter = targets.begin(); tIter != targets.end(); ++tIter)
    {
        GameObject* go = *tIter;
        if (go && sServerFacade.isSpawned(go) && go->GetGoType() == GAMEOBJECT_TYPE_MEETINGSTONE)
            return Teleport(requester, summoner, player);
    }

    ai->TellPlayerNoFacing(requester, summoner == bot ? "There is no meeting stone nearby" : "There is no meeting stone near you");
    return false;
}

bool SummonAction::SummonUsingNpcs(Player* requester, Player *summoner, Player *player)
{
    if (!sPlayerbotAIConfig.summonAtInnkeepersEnabled)
        return false;

    std::list<Unit*> targets;
    AnyUnitInObjectRangeCheck u_check(summoner, sPlayerbotAIConfig.sightDistance);
    UnitListSearcher<AnyUnitInObjectRangeCheck> searcher(targets, u_check);
    Cell::VisitAllObjects(summoner, searcher, sPlayerbotAIConfig.sightDistance);
    for(std::list<Unit*>::iterator tIter = targets.begin(); tIter != targets.end(); ++tIter)
    {
        Unit* unit = *tIter;
        if (unit && unit->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_INNKEEPER))
        {
            if (!player->HasItemCount(6948, 1, false))
            {
                ai->TellPlayerNoFacing(requester, player == bot ? "I have no hearthstone" : "You have no hearthstone");
                return false;
            }

            if (!sServerFacade.IsSpellReady(player, 8690))
            {
                ai->TellPlayerNoFacing(requester, player == bot ? "My hearthstone is not ready" : "Your hearthstone is not ready");
                return false;
            }

            // Trigger cooldown
            SpellEntry const* spellInfo = sServerFacade.LookupSpellInfo(8690);
            if (!spellInfo)
                return false;
            Spell spell(player, spellInfo,
#ifdef MANGOS
                    0
#endif
#ifdef CMANGOS
                    TRIGGERED_OLD_TRIGGERED
#endif
                    );
            spell.SendSpellCooldown();

            return Teleport(requester, summoner, player);
        }
    }

    ai->TellPlayerNoFacing(requester, summoner == bot ? "There are no innkeepers nearby" : "There are no innkeepers near you");
    return false;
}

std::string SummonAction::EntryBlockReason(Player *summoner, Player *player)
{
    uint32 mapId = summoner->GetMapId();
    if (player->GetMapId() == mapId)
        return "";

    // Only maps entered through an area trigger (dungeons, raids) have entry rules.
    AreaTrigger const* at = sObjectMgr.GetMapEntranceTrigger(mapId);
    if (!at)
        return "";

    // The same check Player::TeleportTo makes. Without it a refused summon is silent.
    uint32 misc = 0;
    AreaLockStatus status = player->GetAreaTriggerLockStatus(at, misc);
    if (status == AREA_LOCKSTATUS_OK)
        return "";

    MapEntry const* entry = sMapStore.LookupEntry(mapId);
    std::ostringstream out;
    out << "Can't enter " << (entry ? entry->name[0] : "that instance") << ": ";
    switch (status)
    {
        case AREA_LOCKSTATUS_TOO_LOW_LEVEL: out << "needs level " << misc; break;
        case AREA_LOCKSTATUS_RAID_LOCKED: out << "needs a raid group"; break;
        case AREA_LOCKSTATUS_QUEST_NOT_COMPLETED: out << "needs the attunement quest"; break;
        case AREA_LOCKSTATUS_MISSING_ITEM: out << "needs the key item " << misc; break;
        case AREA_LOCKSTATUS_ZONE_IN_COMBAT: out << "a boss fight is in progress"; break;
        case AREA_LOCKSTATUS_INSTANCE_IS_FULL:
        {
            out << "it is full";
            Map* map = summoner->GetMap();
            if (map && map->IsDungeon())
                out << " (" << ((DungeonMap*)map)->GetPlayersCountExceptGMs() << "/" << ((DungeonMap*)map)->GetMaxPlayers() << ")";
            break;
        }
        case AREA_LOCKSTATUS_HAS_BIND:
        case AREA_LOCKSTATUS_NOT_ALLOWED: out << "saved to a different copy of it"; break;
        case AREA_LOCKSTATUS_TOO_MANY_INSTANCE: out << "too many instances entered this hour"; break;
        case AREA_LOCKSTATUS_PVP_RANK: out << "needs a higher PvP rank"; break;
        default: out << "not allowed"; break;
    }
    return out.str();
}

bool SummonAction::Teleport(Player* requester, Player *summoner, Player *player)
{
    if (summoner != player)
    {
        std::string reason = EntryBlockReason(summoner, player);
        if (!reason.empty())
        {
            // noRepeat off: every summon attempt gets its answer.
            ai->TellPlayerNoFacing(requester, reason, PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, true, false);
            return false;
        }
    }

    if (!summoner->IsBeingTeleported() && !player->IsBeingTeleported() && summoner != player)
    {
        float followAngle = GetFollowAngle();
        for (double angle = followAngle - M_PI; angle <= followAngle + M_PI; angle += M_PI / 4)
        {
            uint32 mapId = summoner->GetMapId();
            float x = summoner->GetPositionX() + cos(angle) * ai->GetRange("follow");
            float y = summoner->GetPositionY() + sin(angle) * ai->GetRange("follow");
            float z = summoner->GetPositionZ();
            summoner->UpdateGroundPositionZ(x, y, z);

            if (!summoner->IsWithinLOS(x, y, z + player->GetCollisionHeight(), true))
            {
                x = summoner->GetPositionX();
                y = summoner->GetPositionY();
                z = summoner->GetPositionZ();
            }

            if (summoner->IsWithinLOS(x, y, z + player->GetCollisionHeight(), true))
            {
                bool resurrectPlayer = false;
                if (sServerFacade.UnitIsDead(player) && sServerFacade.IsAlive(summoner))
                {
                    if (!ai->IsSafe(player) || !ai->IsSafe(summoner))
                        return false;

                    resurrectPlayer = true;
                }

                // Dead target: a summon request cannot be accepted, so send a resurrect request
                // instead - the target teleports itself to the spot and resurrects itself. Alive
                // target: a normal summon request. Only a transport boarding or a rejected request
                // falls back to a direct, thread-safe teleport on the acting bot's own thread.
                ObjectGuid summonerGuid = summoner->GetObjectGuid();
                bool moveOnTransport = (summoner->GetTransport() != nullptr);

                bool handled = false;
                if (resurrectPlayer)
                    handled = PlayerbotAI::SendResurrectRequest(summoner, player, mapId, x, y, z);
                if (!handled && !moveOnTransport)
                    handled = PlayerbotAI::SendSummonRequest(summoner, player, mapId, x, y, z);

                if (!handled)
                {
                    ai->RunOnOwningThread(player, [mapId, x, y, z, resurrectPlayer, moveOnTransport, summonerGuid](Player* p)
                    {
                        if (resurrectPlayer)
                        {
                            p->ResurrectPlayer(1.0f, false);
                            p->SpawnCorpseBones();
                        }

                        if (p->IsTaxiFlying())
                        {
                            p->TaxiFlightInterrupt();
                            p->GetMotionMaster()->MovementExpired();
                        }

                        p->GetMotionMaster()->Clear();
                        p->TeleportTo(mapId, x, y, z, 0);
                        if (p->isRealPlayer())
                            p->SendHeartBeat();

                        if (moveOnTransport)
                        {
                            if (Player* s = sObjectAccessor.FindPlayer(summonerGuid))
                            {
                                if (GenericTransport* transport = s->GetTransport())
                                {
                                    // Board on the summoner's spot. We do this explicitly instead of
                                    // passing the transport to TeleportTo: that path is client-oriented
                                    // (it wants local coords on a far teleport but world coords on a near
                                    // one). UpdatePassengerPosition skips us until we are on the
                                    // transport's map, so boarding a still-teleporting player is safe.
                                    p->m_movementInfo.t_pos = s->m_movementInfo.GetTransportPos();
                                    transport->AddPassenger(p, false);
                                }
                            }
                        }
                    });
                }

                if (resurrectPlayer)
                    ai->TellPlayerNoFacing(requester, "I live, again!");
                    
                if(ai->HasStrategy("stay", BotState::BOT_STATE_NON_COMBAT))
                    SET_AI_VALUE2(PositionEntry, "pos", "stay", PositionEntry(x, y, z, mapId));
                if (ai->HasStrategy("guard", BotState::BOT_STATE_NON_COMBAT))
                    SET_AI_VALUE2(PositionEntry, "pos", "guard", PositionEntry(x, y, z, mapId));

                return true;
            }
        }
    }

    if(summoner != player)
        ai->TellPlayerNoFacing(requester, "Not enough place to summon");
    return false;
}

bool AcceptSummonAction::Execute(Event& event)
{
    WorldPacket p(event.getPacket());
    p.rpos(0);
    ObjectGuid summonerGuid;
    p >> summonerGuid;

    // The core drops the answer of a dead or fighting player without a word, and the
    // request is not offered again, so say why the summon did not happen.
    if (!bot->IsAlive() || bot->IsInCombat())
    {
        if (Player* master = GetMaster())
            ai->TellPlayerNoFacing(master, bot->IsAlive() ? "In combat, can't take the summon" : "Dead, can't take the summon",
                PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, true, false);
        return false;
    }

    WorldPacket response(CMSG_SUMMON_RESPONSE);
    response << summonerGuid;
#if defined(MANGOSBOT_ONE) || defined(MANGOSBOT_TWO)
    response << uint8(1);
#endif
    bot->GetSession()->HandleSummonResponseOpcode(response);
    
    return true;
}
