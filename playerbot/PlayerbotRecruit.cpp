// .bot recruit / .bot release
//
// Recruit pulls free random bots of a role into the master's group and
// summons them; release sends them back to the random bot pool. Roles are
// read from the bot's talents and stance (AiFactory::GetPlayerRoles), so a
// recruit is whatever the pool already holds: nothing about the bot changes.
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

    // The role a bot actually fills: tank and healer from its talents and
    // stance, dps split into melee and ranged.
    RecruitRole RoleOf(Player* bot)
    {
        BotRoles roles = AiFactory::GetPlayerRoles(bot);
        if (roles & BOT_ROLE_TANK)
            return RecruitRole::TANK;
        if (roles & BOT_ROLE_HEALER)
            return RecruitRole::HEAL;
        return bot->GetPlayerbotAI()->IsRanged(bot, false) ? RecruitRole::RANGED : RecruitRole::MELEE;
    }

    bool RoleMatches(RecruitRole wanted, RecruitRole actual)
    {
        if (wanted == RecruitRole::ANY || wanted == actual)
            return true;
        return wanted == RecruitRole::DPS && (actual == RecruitRole::MELEE || actual == RecruitRole::RANGED);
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
        if (sRandomPlayerbotMgr.GetValue(bot, "temporary"))
            return false;
        return true;
    }

    void RecruitNow(ObjectGuid masterGuid, RecruitRole role, uint8 cls, uint32 count)
    {
        Player* master = sObjectAccessor.FindPlayer(masterGuid);
        if (!master || !master->IsInWorld())
            return;

        Group* group = master->GetGroup();
        uint32 groupSize = group ? group->GetMembersCount() : 1;
        if (groupSize >= MAX_RAID_SIZE)
        {
            Tell(masterGuid, "Recruit: your raid is full");
            return;
        }
        count = std::min(count, MAX_RAID_SIZE - groupSize);

        uint32 level = master->GetLevel();
        uint32 minLevel = level > RECRUIT_LEVEL_RANGE ? level - RECRUIT_LEVEL_RANGE : 1;
        uint32 maxLevel = level + RECRUIT_LEVEL_RANGE;

        // Closest level first, then bots already on the master's map; ties
        // in random order so the same bot isn't always the one picked.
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

            Player* bot = candidate.second;
            PlayerbotAI* ai = bot->GetPlayerbotAI();

            // "create group" lets the join action turn a full party into a
            // raid and accept the invite itself, as for ".bot create group=".
            if (!ai->DoSpecificAction("join", Event("create group", "", master), true) || bot->GetGroup() != master->GetGroup())
                continue;

            ++recruited;
            std::ostringstream out;
            out << "Recruited " << bot->GetName() << " (level " << bot->GetLevel() << " "
                << ChatHelper::formatClass(bot->getClass()) << ", " << RoleText(RoleOf(bot)) << ")";

            if (!ai->DoSpecificAction("summon", Event("recruit", "", master), true))
                out << " - could not summon it to you (needs a GM account or AiPlayerbot.NonGmFreeSummon = 1)";

            Tell(masterGuid, out.str());
        }

        if (recruited < count)
        {
            std::ostringstream out;
            out << "Recruit: ";
            if (recruited)
                out << "only " << recruited << " of " << count << " found. ";
            out << "No more free " << (cls ? ChatHelper::formatClass(cls) + " " : "") << RoleText(role)
                << " of your faction at level " << minLevel << "-" << maxLevel << " is online right now";
            Tell(masterGuid, out.str());
        }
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
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->getSource();
            if (!member || member == master || !member->GetPlayerbotAI())
                continue;
            if (!all && names.find(member->GetName()) == names.end())
                continue;

            names.erase(member->GetName());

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

        if (bots.empty() && all)
            Tell(masterGuid, "Release: no random bots in your group");

        // "leave" from the master drops the bot's master and resets its
        // strategies, so it carries on as a random bot where it stands.
        for (Player* bot : bots)
        {
            std::string name = bot->GetName();
            if (bot->GetPlayerbotAI()->DoSpecificAction("leave", Event("release", "", master), true) && !bot->GetGroup())
                Tell(masterGuid, "Released " + name);
            else
                Tell(masterGuid, "Release: " + name + " did not leave the group");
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

        messages.push_back("recruit: did not understand '" + arg + "'");
        messages.push_back(GetCommandTexts("recruit"));
        return messages;
    }

    if (role == RecruitRole::ANY && !cls)
    {
        messages.push_back(GetCommandTexts("recruit"));
        return messages;
    }

    ObjectGuid masterGuid = master->GetObjectGuid();
    sWorld.GetMessager().AddMessage([masterGuid, role, cls, count](World* /*world*/)
    {
        RecruitNow(masterGuid, role, cls, count);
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
