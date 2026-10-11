// SPDX-License-Identifier: MIT
// Copyright (c) 2026 nzkritik
//
// Written for this fork of CMaNGOS PlayerBots; this file alone is MIT. Built
// into PlayerBots and the CMaNGOS core, the combined program is distributed
// under the GPL (MIT is GPL-compatible).
//
// .bot recruit / .bot release
//
// Recruit pulls free random bots of a role into the master's group and
// summons them; release logs them out at once, back into the random bot
// pool's normal rotation. Roles are
// read from the bot's talents and stance (AiFactory::GetPlayerRoles), so a
// recruit is whatever the pool already holds: nothing about the bot changes.
//
// When no pool bot fits, recruit makes a temporary bot instead: a new
// character at the master's level, specced for the role and in its best gear
// for that level, made through the ".bot create" path (so on the master's
// hidden BOTALT account) and marked "recruit temp" with the master's guid.
// Temporary recruits are deleted on release, and by a sweep once their master
// is offline or they are out of the master's group - which also clears any
// left behind by a crash or restart.
//
// Both commands touch bots that live on other maps, so the work runs on the
// world thread through the World messager, the same way
// PlayerbotAI::RunOnOwningThread defers cross-map work. Results are told to
// the master from there.

#include "playerbot/playerbot.h"
#include "playerbot/AiFactory.h"
#include "playerbot/PlayerbotAIConfig.h"
#include "playerbot/RandomPlayerbotMgr.h"
#include "playerbot/ServerFacade.h"
#include "playerbot/strategy/NamedObjectContext.h"

#include <algorithm>
#include <random>

using namespace ai;

namespace
{
    // How far a recruit's level may be from the master's.
    const uint32 RECRUIT_LEVEL_RANGE = 2;
    // How often the sweep looks for temporary recruits to delete, and how
    // long a new one has to log in and join before it is judged.
    const time_t TEMP_SWEEP_INTERVAL = 30;
    const time_t TEMP_JOIN_GRACE = 120;
    const char* TEMP_EVENT = "recruit temp";
    // How long offline pool bots get to log in before temporary bots are
    // made for what is still missing.
    const time_t OFFLINE_WAIT = 30;

    enum class RecruitRole
    {
        ANY,
        TANK,
        HEAL,
        DPS,
        MELEE,
        RANGED
    };

    bool ParseRole(const std::string& text, RecruitRole& role)
    {
        if (text == "tank")
            role = RecruitRole::TANK;
        else if (text == "heal" || text == "healer")
            role = RecruitRole::HEAL;
        else if (text == "dps")
            role = RecruitRole::DPS;
        else if (text == "melee" || text == "mdps" || text == "meleedps")
            role = RecruitRole::MELEE;
        else if (text == "ranged" || text == "range" || text == "rdps" || text == "rangedps")
            role = RecruitRole::RANGED;
        else
            return false;
        return true;
    }

    std::string RoleText(RecruitRole role)
    {
        switch (role)
        {
            case RecruitRole::TANK: return "tank";
            case RecruitRole::HEAL: return "healer";
            case RecruitRole::DPS: return "dps";
            case RecruitRole::MELEE: return "melee dps";
            case RecruitRole::RANGED: return "ranged dps";
            default: return "bot";
        }
    }

    // The role a player or bot actually fills: tank and healer from its
    // talents and stance, dps split into melee and ranged. A real player
    // (like=) has no bot AI to ask, so the melee/ranged split comes from the
    // class, as PlayerbotAI::IsRanged does for bots without a strategy.
    RecruitRole RoleOf(Player* player)
    {
        BotRoles roles = AiFactory::GetPlayerRoles(player);
        if (roles & BOT_ROLE_TANK)
            return RecruitRole::TANK;
        if (roles & BOT_ROLE_HEALER)
            return RecruitRole::HEAL;

        if (PlayerbotAI* ai = player->GetPlayerbotAI())
            return ai->IsRanged(player, false) ? RecruitRole::RANGED : RecruitRole::MELEE;

        switch (player->getClass())
        {
            case CLASS_WARRIOR:
            case CLASS_PALADIN:
            case CLASS_ROGUE:
                return RecruitRole::MELEE;
            case CLASS_DRUID: // cat, bear, dire bear
                return player->HasAura(768) || player->HasAura(5487) || player->HasAura(9634) ? RecruitRole::MELEE : RecruitRole::RANGED;
            default:
                return RecruitRole::RANGED;
        }
    }

    bool RoleMatches(RecruitRole wanted, RecruitRole actual)
    {
        if (wanted == RecruitRole::ANY || wanted == actual)
            return true;
        return wanted == RecruitRole::DPS && (actual == RecruitRole::MELEE || actual == RecruitRole::RANGED);
    }

    // Classes a temporary recruit of each role is made from. Druids are left
    // out of the dps lists: their melee/ranged split depends on form.
    const std::vector<uint8>& ClassesFor(RecruitRole role)
    {
        static const std::vector<uint8> tank = { CLASS_WARRIOR, CLASS_PALADIN, CLASS_DRUID };
        static const std::vector<uint8> heal = { CLASS_PRIEST, CLASS_PALADIN, CLASS_SHAMAN, CLASS_DRUID };
        static const std::vector<uint8> melee = { CLASS_WARRIOR, CLASS_ROGUE, CLASS_PALADIN, CLASS_SHAMAN };
        static const std::vector<uint8> ranged = { CLASS_MAGE, CLASS_WARLOCK, CLASS_HUNTER };
        static const std::vector<uint8> dps = { CLASS_WARRIOR, CLASS_ROGUE, CLASS_PALADIN, CLASS_SHAMAN, CLASS_MAGE, CLASS_WARLOCK, CLASS_HUNTER };
        static const std::vector<uint8> any = { CLASS_WARRIOR, CLASS_PALADIN, CLASS_HUNTER, CLASS_ROGUE, CLASS_PRIEST, CLASS_SHAMAN, CLASS_MAGE, CLASS_WARLOCK, CLASS_DRUID };

        switch (role)
        {
            case RecruitRole::TANK: return tank;
            case RecruitRole::HEAL: return heal;
            case RecruitRole::MELEE: return melee;
            case RecruitRole::RANGED: return ranged;
            case RecruitRole::DPS: return dps;
            default: return any;
        }
    }

    // Classes whose pool characters may turn out to fill a role once their
    // talents can be read: wider than ClassesFor, which only lists classes
    // a role is reliably made from.
    const std::vector<uint8>& ClassesThatMayBe(RecruitRole role)
    {
        static const std::vector<uint8> tank = { CLASS_WARRIOR, CLASS_PALADIN, CLASS_DRUID };
        static const std::vector<uint8> heal = { CLASS_PRIEST, CLASS_PALADIN, CLASS_SHAMAN, CLASS_DRUID };
        static const std::vector<uint8> melee = { CLASS_WARRIOR, CLASS_ROGUE, CLASS_PALADIN, CLASS_SHAMAN, CLASS_DRUID };
        static const std::vector<uint8> ranged = { CLASS_MAGE, CLASS_WARLOCK, CLASS_HUNTER, CLASS_PRIEST, CLASS_SHAMAN, CLASS_DRUID };

        switch (role)
        {
            case RecruitRole::TANK: return tank;
            case RecruitRole::HEAL: return heal;
            case RecruitRole::MELEE: return melee;
            case RecruitRole::RANGED: return ranged;
            default: return ClassesFor(RecruitRole::ANY);
        }
    }

    // In 1.12 paladins are Alliance-only and shamans Horde-only.
    bool ClassOnTeam(uint8 cls, Team team)
    {
        if (cls == CLASS_PALADIN)
            return team == ALLIANCE;
        if (cls == CLASS_SHAMAN)
            return team == HORDE;
        return true;
    }

    // The ".bot create" role= value for a recruit role.
    std::string CreateRoleText(RecruitRole role)
    {
        switch (role)
        {
            case RecruitRole::TANK: return "tank";
            case RecruitRole::HEAL: return "healer";
            default: return "dps";
        }
    }

    void Tell(ObjectGuid masterGuid, const std::string& text)
    {
        if (Player* master = sObjectAccessor.FindPlayer(masterGuid))
            ChatHandler(master->GetSession()).PSendSysMessage("%s", text.c_str());
    }

    // A pool bot that can be taken right now without pulling it out of
    // something it is doing.
    bool IsFree(Player* bot)
    {
        if (!bot->IsInWorld() || bot->IsBeingTeleported() || bot->GetSession()->isLogingOut())
            return false;
        if (!bot->GetPlayerbotAI())
            return false;
        if (bot->GetGroup() || bot->GetGroupInvite())
            return false;
        if (!sServerFacade.IsAlive(bot) || sServerFacade.IsInCombat(bot))
            return false;
        if (bot->InBattleGround() || bot->InBattleGroundQueue() || bot->IsTaxiFlying())
            return false;
        if (sRandomPlayerbotMgr.GetValue(bot, "temporary") || sRandomPlayerbotMgr.GetValue(bot, TEMP_EVENT))
            return false;
        return true;
    }

    // Join the master's group and come to the master. Says what happened.
    bool TakeRecruit(Player* master, Player* bot)
    {
        PlayerbotAI* ai = bot->GetPlayerbotAI();

        // "create group" lets the join action turn a full party into a
        // raid and accept the invite itself, as for ".bot create group=".
        if (!ai->DoSpecificAction("join", Event("create group", "", master), true) || bot->GetGroup() != master->GetGroup())
            return false;

        std::ostringstream out;
        out << "Recruited " << bot->GetName() << " (level " << bot->GetLevel() << " "
            << ChatHelper::formatClass(bot->getClass()) << ", " << RoleText(RoleOf(bot)) << ")";

        if (!ai->DoSpecificAction("summon", Event("recruit", "", master), true))
            out << " - could not summon it to you (needs a GM account or AiPlayerbot.NonGmFreeSummon = 1)";

        Tell(master->GetObjectGuid(), out.str());
        return true;
    }

    uint32 GroupRoom(Player* master)
    {
        Group* group = master->GetGroup();
        uint32 size = group ? group->GetMembersCount() : 1;
        return size < MAX_RAID_SIZE ? MAX_RAID_SIZE - size : 0;
    }

    void LevelWindow(Player* master, uint32& minLevel, uint32& maxLevel)
    {
        uint32 level = master->GetLevel();
        minLevel = level > RECRUIT_LEVEL_RANGE ? level - RECRUIT_LEVEL_RANGE : 1;
        maxLevel = level + RECRUIT_LEVEL_RANGE;
    }

    // Free online pool bots: closest level first, then bots already on the
    // master's map; ties in random order so the same bot isn't always the
    // one picked. Returns how many joined.
    uint32 RecruitOnline(Player* master, RecruitRole role, uint8 cls, uint32 count)
    {
        uint32 level = master->GetLevel();
        uint32 minLevel, maxLevel;
        LevelWindow(master, minLevel, maxLevel);

        std::vector<std::pair<uint32, Player*>> candidates;
        sRandomPlayerbotMgr.ForEachPlayerbot([&](Player* bot)
        {
            if (bot->GetTeam() != master->GetTeam())
                return;
            if (cls && bot->getClass() != cls)
                return;
            if (bot->GetLevel() < minLevel || bot->GetLevel() > maxLevel)
                return;
            if (!IsFree(bot) || !RoleMatches(role, RoleOf(bot)))
                return;

            uint32 levelGap = bot->GetLevel() > level ? bot->GetLevel() - level : level - bot->GetLevel();
            uint32 score = levelGap * 2 + (bot->GetMapId() == master->GetMapId() ? 0 : 1);
            candidates.push_back(std::make_pair(score, bot));
        });

        std::shuffle(candidates.begin(), candidates.end(), std::mt19937(urand(0, 0x7FFFFFFF)));
        std::stable_sort(candidates.begin(), candidates.end(),
            [](const std::pair<uint32, Player*>& a, const std::pair<uint32, Player*>& b) { return a.first < b.first; });

        uint32 recruited = 0;
        for (auto& candidate : candidates)
        {
            if (recruited >= count)
                break;
            if (TakeRecruit(master, candidate.second))
                ++recruited;
        }
        return recruited;
    }

    // Offline pool characters that could fill the role, logged in through
    // the random bot manager. A character's talents can only be read once it
    // is loaded, so this logs in more than needed and the pending check
    // keeps the ones that fit; the rest stay online as ordinary pool bots.
    std::list<uint32> LoginOffline(Player* master, RecruitRole role, uint8 cls, uint32 count)
    {
        std::list<uint32> guids;
        if (sPlayerbotAIConfig.randomBotAccounts.empty())
            return guids;

        uint32 minLevel, maxLevel;
        LevelWindow(master, minLevel, maxLevel);

        std::ostringstream classes;
        for (uint8 c : ClassesThatMayBe(role))
        {
            if ((!cls || c == cls) && ClassOnTeam(c, master->GetTeam()))
                classes << (classes.tellp() ? "," : "") << uint32(c);
        }

        std::ostringstream races;
        for (uint8 race = RACE_HUMAN; race <= RACE_TROLL; ++race)
        {
            if (Player::TeamForRace(race) == master->GetTeam())
                races << (races.tellp() ? "," : "") << uint32(race);
        }

        std::ostringstream accounts;
        for (uint32 account : sPlayerbotAIConfig.randomBotAccounts)
            accounts << (accounts.tellp() ? "," : "") << account;

        if (!classes.tellp())
            return guids;

        uint32 wanted = std::min<uint32>(count * 2, 10);
        auto result = CharacterDatabase.PQuery(
            "SELECT guid FROM characters WHERE online = 0 AND level BETWEEN %u AND %u"
            " AND class IN (%s) AND race IN (%s) AND account IN (%s)"
            " ORDER BY ABS(CAST(level AS SIGNED) - %u), RAND() LIMIT %u",
            minLevel, maxLevel, classes.str().c_str(), races.str().c_str(), accounts.str().c_str(),
            master->GetLevel(), wanted);
        if (!result)
            return guids;

        do
        {
            uint32 guid = result->Fetch()[0].GetUInt32();
            if (sRandomPlayerbotMgr.AddRandomBot(guid))
                guids.push_back(guid);
        } while (result->NextRow());

        return guids;
    }

    // Temporary bots at the master's level for whatever the pool couldn't
    // supply.
    void MakeTemporaryRecruits(Player* master, RecruitRole role, uint8 cls, uint32 count)
    {
        ObjectGuid masterGuid = master->GetObjectGuid();
        PlayerbotMgr* holder = master->GetPlayerbotMgr();
        if (!holder)
            return;

        count = std::min(count, GroupRoom(master));

        // A class asked for by name only has to be able to fill the role
        // (a ranged shaman, a melee druid); left to choose, pick from the
        // classes the role is reliably made from.
        std::vector<uint8> classes;
        for (uint8 c : cls ? ClassesThatMayBe(role) : ClassesFor(role))
        {
            if ((!cls || c == cls) && ClassOnTeam(c, master->GetTeam()))
                classes.push_back(c);
        }

        if (classes.empty())
        {
            Tell(masterGuid, "Recruit: no " + (cls ? ChatHelper::formatClass(cls) + " " : std::string()) + RoleText(role)
                + " is free, and none can be made: that class can't take that role on your faction");
            return;
        }

        uint32 level = master->GetLevel();
        for (uint32 i = 0; i < count; ++i)
        {
            uint8 tempClass = classes[urand(0, classes.size() - 1)];

            std::ostringstream params;
            params << "level=" << level << " class=" << ChatHelper::formatClass(tempClass)
                   << " role=" << CreateRoleText(role) << " gear=best temporary=1 group=" << master->GetName();

            ObjectGuid guid;
            std::list<std::string> result = holder->CreateTemporaryRecruit(master, params.str(), guid);
            if (!guid)
            {
                Tell(masterGuid, "Recruit: could not make a temporary bot: " + (result.empty() ? std::string("unknown error") : result.front()));
                return;
            }

            std::string name;
            sObjectMgr.GetPlayerNameByGUID(guid, name);
            std::ostringstream out;
            out << "No free " << RoleText(role) << " in the pool: made temporary " << name << " (level " << level << " "
                << ChatHelper::formatClass(tempClass) << ", " << RoleText(role) << "). It joins you in a few seconds"
                << " and is deleted when released or when it leaves your group";
            Tell(masterGuid, out.str());
        }
    }

    // Offline pool bots being logged in for a recruit, waiting to be checked.
    struct PendingRecruit
    {
        ObjectGuid master;
        RecruitRole role;
        uint8 cls;
        uint32 need;
        time_t deadline;
        std::list<uint32> bots;
    };

    std::vector<PendingRecruit> pendingRecruits;

    void RecruitNow(ObjectGuid masterGuid, RecruitRole role, uint8 cls, uint32 count, std::string like)
    {
        Player* master = sObjectAccessor.FindPlayer(masterGuid);
        if (!master || !master->IsInWorld())
            return;

        // like=<name>: the class and role of that player.
        if (!like.empty())
        {
            Player* model = sObjectMgr.GetPlayer(like.c_str());
            if (!model)
            {
                Tell(masterGuid, "Recruit: " + like + " is not online");
                return;
            }
            cls = model->getClass();
            role = RoleOf(model);
            if (!ClassOnTeam(cls, master->GetTeam()))
            {
                Tell(masterGuid, "Recruit: your faction has no " + ChatHelper::formatClass(cls) + "s");
                return;
            }
        }

        uint32 room = GroupRoom(master);
        if (!room)
        {
            Tell(masterGuid, "Recruit: your raid is full");
            return;
        }
        count = std::min(count, room);

        uint32 need = count - RecruitOnline(master, role, cls, count);
        if (!need)
            return;

        std::list<uint32> loggingIn = LoginOffline(master, role, cls, need);
        if (loggingIn.empty())
        {
            MakeTemporaryRecruits(master, role, cls, need);
            return;
        }

        std::ostringstream out;
        out << "Recruit: " << need << " more wanted; logging in " << loggingIn.size()
            << " offline pool bot(s) to check. Anything still missing in " << OFFLINE_WAIT << "s is made as a temporary bot";
        Tell(masterGuid, out.str());

        pendingRecruits.push_back({ masterGuid, role, cls, need, time(nullptr) + OFFLINE_WAIT, loggingIn });
    }

    void ReleaseNow(ObjectGuid masterGuid, std::set<std::string> names, bool all)
    {
        Player* master = sObjectAccessor.FindPlayer(masterGuid);
        if (!master || !master->IsInWorld())
            return;

        Group* group = master->GetGroup();
        if (!group)
        {
            Tell(masterGuid, "Release: you are not in a group");
            return;
        }

        // Collect first: leaving changes the member list being walked.
        std::vector<Player*> bots;
        std::vector<std::pair<ObjectGuid, std::string>> temps;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->getSource();
            if (!member || member == master || !member->GetPlayerbotAI())
                continue;
            if (!all && names.find(member->GetName()) == names.end())
                continue;

            names.erase(member->GetName());

            if (sRandomPlayerbotMgr.GetValue(member, TEMP_EVENT))
            {
                temps.push_back(std::make_pair(member->GetObjectGuid(), std::string(member->GetName())));
                continue;
            }

            // Only pool bots go back to the pool. The player's own alts and
            // bots from ".bot create" have no pool to return to.
            if (!sRandomPlayerbotMgr.IsRandomBot(member))
            {
                if (!all)
                    Tell(masterGuid, std::string("Release: ") + member->GetName() + " is not a random bot; use .bot remove");
                continue;
            }
            bots.push_back(member);
        }

        for (const std::string& name : names)
            Tell(masterGuid, "Release: no bot called " + name + " in your group");

        if (bots.empty() && temps.empty() && all)
            Tell(masterGuid, "Release: no random bots in your group");

        for (auto& temp : temps)
        {
            if (PlayerbotHolder::DeleteTemporaryRecruit(temp.first))
                Tell(masterGuid, "Released " + temp.second + " (temporary bot, deleted)");
            else
            {
                // Mid-teleport: out of the group now, so the sweep, which
                // deletes temporary recruits that are not with their master,
                // gets it. The group is looked up again: deleting the bots
                // before this one may have disbanded it.
                if (Group* current = master->GetGroup())
                    Player::RemoveFromGroup(current, temp.first);
                Tell(masterGuid, "Release: " + temp.second + " is busy; it will be deleted shortly");
            }
        }

        // Pool bots leave and log out at once. "leave" from the master drops
        // the bot's master and resets its strategies. Clearing its "add"
        // time is how the random bot manager marks a bot as due to log out,
        // so it doesn't log it straight back in (with RandomBotTimedLogout,
        // the default); the pool tops itself up with other bots as usual.
        for (Player* bot : bots)
        {
            std::string name = bot->GetName();
            uint32 lowguid = bot->GetGUIDLow();

            bot->GetPlayerbotAI()->DoSpecificAction("leave", Event("release", "", master), true);
            if (bot->GetGroup())
                Player::RemoveFromGroup(bot->GetGroup(), bot->GetObjectGuid());

            sRandomPlayerbotMgr.SetValue(lowguid, "add", 0);

            // A bot mid-teleport can't be logged out cleanly; the random bot
            // manager logs it out on its next pass instead.
            if (bot->IsBeingTeleported())
            {
                Tell(masterGuid, "Released " + name + " (logging out shortly)");
                continue;
            }

            sRandomPlayerbotMgr.LogoutPlayerBot(lowguid);
            Tell(masterGuid, "Released " + name + " (logged out)");
        }
    }
}

std::list<std::string> PlayerbotHolder::HandleRecruit(Player* master, const std::string param, AccountTypes security)
{
    std::list<std::string> messages;

    if (!master)
    {
        messages.push_back("recruit needs an in-game master");
        return messages;
    }

    RecruitRole role = RecruitRole::ANY;
    uint8 cls = 0;
    uint32 count = 1;
    std::string like;
    bool likeGiven = false;

    std::vector<std::string> args = Qualified::getMultiQualifiers(param, " ");
    for (const auto& arg : args)
    {
        size_t eqPos = arg.find('=');
        std::string key = eqPos == std::string::npos ? "" : arg.substr(0, eqPos);
        std::string value = eqPos == std::string::npos ? "" : arg.substr(eqPos + 1);

        if (key == "role" && ParseRole(value, role))
            continue;
        if (key == "class" && (cls = ChatHelper::parseClass(value)))
            continue;
        if (key == "count" && Qualified::isValidNumberString(value) && stoi(value) > 0)
        {
            count = std::min<uint32>(stoi(value), MAX_RAID_SIZE - 1);
            continue;
        }
        // like=<name>, or "like" alone for the targeted player.
        if (key == "like" || arg == "like")
        {
            like = value;
            likeGiven = true;
            continue;
        }

        messages.push_back("recruit: did not understand '" + arg + "'");
        messages.push_back(GetCommandTexts("recruit"));
        return messages;
    }

    if (likeGiven)
    {
        if (role != RecruitRole::ANY || cls)
        {
            messages.push_back("recruit: like= copies a player's class and role, so it can't be combined with role= or class=");
            return messages;
        }

        if (like.empty() && master->GetTarget() && master->GetTarget()->IsPlayer())
            like = master->GetTarget()->GetName();

        if (like.empty() || !normalizePlayerName(like))
        {
            messages.push_back("recruit: like needs a player name, or a player targeted");
            return messages;
        }
    }
    else if (role == RecruitRole::ANY && !cls)
    {
        messages.push_back(GetCommandTexts("recruit"));
        return messages;
    }

    ObjectGuid masterGuid = master->GetObjectGuid();
    sWorld.GetMessager().AddMessage([masterGuid, role, cls, count, like](World* /*world*/)
    {
        RecruitNow(masterGuid, role, cls, count, like);
    });

    return messages;
}

std::list<std::string> PlayerbotHolder::HandleRelease(Player* master, const std::string param, AccountTypes security)
{
    std::list<std::string> messages;

    if (!master)
    {
        messages.push_back("release needs an in-game master");
        return messages;
    }

    std::set<std::string> names;
    bool all = param == "all";

    if (!all)
    {
        for (std::string name : Qualified::getMultiQualifiers(param, ","))
        {
            name.erase(0, name.find_first_not_of(' '));
            name.erase(name.find_last_not_of(' ') + 1);
            if (!name.empty() && normalizePlayerName(name))
                names.insert(name);
        }

        // No name: the targeted group member, as other .bot commands do.
        if (names.empty() && master->GetTarget() && master->GetTarget()->IsPlayer())
            names.insert(master->GetTarget()->GetName());

        if (names.empty())
        {
            messages.push_back(GetCommandTexts("release"));
            return messages;
        }
    }

    ObjectGuid masterGuid = master->GetObjectGuid();
    sWorld.GetMessager().AddMessage([masterGuid, names, all](World* /*world*/)
    {
        ReleaseNow(masterGuid, names, all);
    });

    return messages;
}

std::list<std::string> PlayerbotHolder::CreateTemporaryRecruit(Player* master, const std::string& params, ObjectGuid& guid)
{
    std::list<std::string> messages;
    guid = ObjectGuid();

    CreateBot(master, params, messages, guid);

    if (guid)
        sRandomPlayerbotMgr.SetValue(guid.GetCounter(), TEMP_EVENT, master->GetGUIDLow());

    return messages;
}

bool PlayerbotHolder::DeleteTemporaryRecruit(ObjectGuid guid)
{
    // A bot that is mid-teleport or still logging in can't be logged out
    // cleanly; the next sweep gets it.
    Player* bot = sObjectMgr.GetPlayer(guid, false);
    if (bot && (!bot->IsInWorld() || bot->IsBeingTeleported() || !bot->GetPlayerbotAI() || !bot->GetPlayerbotAI()->GetHolder()))
        return false;

    // DeleteBot logs the bot out through the holder that owns it.
    PlayerbotHolder* holder = bot ? bot->GetPlayerbotAI()->GetHolder() : &sRandomPlayerbotMgr;
    holder->DeleteBot(guid, true);

    uint32 lowguid = guid.GetCounter();
    auto it = std::remove_if(sPlayerbotAIConfig.freeAltBots.begin(), sPlayerbotAIConfig.freeAltBots.end(),
        [lowguid](std::pair<uint32, uint32> i) { return i.second == lowguid; });
    sPlayerbotAIConfig.freeAltBots.erase(it, sPlayerbotAIConfig.freeAltBots.end());

    sRandomPlayerbotMgr.SetValue(lowguid, TEMP_EVENT, 0);
    sRandomPlayerbotMgr.SetValue(lowguid, "temporary", 0);
    CharacterDatabase.PExecute("DELETE FROM ai_playerbot_random_bots WHERE bot = '%u'", lowguid);

    return true;
}

void PlayerbotHolder::SweepTemporaryRecruits()
{
    static time_t nextSweep = 0;
    time_t now = time(nullptr);
    if (now < nextSweep)
        return;
    nextSweep = now + TEMP_SWEEP_INTERVAL;

    auto result = CharacterDatabase.PQuery("SELECT bot, `value`, `time` FROM ai_playerbot_random_bots WHERE owner = 0 AND event = '%s'", TEMP_EVENT);
    if (!result)
        return;

    std::vector<ObjectGuid> expired;
    do
    {
        Field* fields = result->Fetch();
        ObjectGuid botGuid = ObjectGuid(HIGHGUID_PLAYER, fields[0].GetUInt32());
        ObjectGuid masterGuid = ObjectGuid(HIGHGUID_PLAYER, fields[1].GetUInt32());
        time_t created = fields[2].GetUInt32();

        // Not found in world is fine while zoning: these look up loading
        // players too.
        Player* master = sObjectMgr.GetPlayer(masterGuid, false);
        Player* bot = sObjectMgr.GetPlayer(botGuid, false);

        bool withMaster = bot && bot->GetGroup() && bot->GetGroup()->IsMember(masterGuid);
        if (!master || (!withMaster && now - created > TEMP_JOIN_GRACE))
            expired.push_back(botGuid);
    } while (result->NextRow());

    for (ObjectGuid guid : expired)
    {
        if (DeleteTemporaryRecruit(guid))
            sLog.outString("Playerbots: deleted temporary recruit #%u", guid.GetCounter());
    }
}

void PlayerbotHolder::ProcessPendingRecruits()
{
    if (pendingRecruits.empty())
        return;

    time_t now = time(nullptr);
    for (auto request = pendingRecruits.begin(); request != pendingRecruits.end();)
    {
        // Master gone: the logged-in bots simply stay as pool bots.
        Player* master = sObjectMgr.GetPlayer(request->master, false);
        if (!master)
        {
            request = pendingRecruits.erase(request);
            continue;
        }

        // Wait out the master's loading screens.
        if (!master->IsInWorld() || master->IsBeingTeleported())
        {
            ++request;
            continue;
        }

        request->need = std::min(request->need, GroupRoom(master));

        for (auto guid = request->bots.begin(); guid != request->bots.end() && request->need;)
        {
            Player* bot = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, *guid));
            if (!bot || !bot->GetPlayerbotAI())
            {
                ++guid; // still logging in
                continue;
            }

            guid = request->bots.erase(guid);
            if (IsFree(bot) && RoleMatches(request->role, RoleOf(bot)) && TakeRecruit(master, bot))
                --request->need;
        }

        if (request->need && !request->bots.empty() && now < request->deadline)
        {
            ++request;
            continue;
        }

        if (request->need)
            MakeTemporaryRecruits(master, request->role, request->cls, request->need);

        request = pendingRecruits.erase(request);
    }
}
