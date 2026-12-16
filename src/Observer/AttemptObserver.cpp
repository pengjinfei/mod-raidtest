#include "AttemptObserver.h"
#include "AreaDefines.h"
#include "CombatEventBus.h"
#include "DynamicObject.h"
#include "SpellAuras.h"
#include "Timer.h"
#include "CellImpl.h"
#include "Creature.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "GroupMgr.h"
#include "InstanceScript.h"
#include "LastMovementValue.h"
#include "Log.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "Map.h"
#include "PathGenerator.h"
#include "Player.h"
#include "Playerbots.h"
#include "Spell.h"
#include "ThreatManager.h"
#include "StringFormat.h"
#include <algorithm>
#include <list>
#include <utility>
#include "GameTime.h"
#include "SpellHistory.h"

namespace
{
    // 三次采样守卫：终态条件需连续 3 个世界 tick 成立才提交。
    constexpr uint32 kSampleConfirmTicks = 3;
    // 团灭窗口：全员在这么短的时间内相继阵亡即判 wipe。取值依据见 Tick 内「团灭窗口判据」
    // 的实测段（wipe 场中位 31s、kill 场最小 735s，60s 落在空档里）。
    constexpr uint32 kWipeClusterMs = 60000;
    // 卡壳判定窗口：boss 存在但脱离战斗且全团存活连续 N 个采样 → aborted。
    constexpr uint32 kStuckAbortTicks = 40;   // ~4-8s（名义世界 tick 100ms）
    // 脚本事件停滞窗口：Tribunal 小怪最长 32 秒一波且全区域入战，进行中的事件不会让
    // 残存者连续 45 秒脱战。
    constexpr uint32 kScriptedEventStallMs = 45000;
    constexpr uint32 kIngvarEntry = 23954;
    constexpr uint32 kIngvarUndeadDisplayId = 26351;
    constexpr uint32 kIngvarSmashSpell = 42669;
    constexpr uint32 kIngvarSmashHeroicSpell = 59706;
    constexpr uint32 kIngvarDarkSmashSpell = 42723;
    constexpr uint32 kIngvarDarkSmashHeroicSpell = 59709;
    constexpr uint32 kIngvarThrowEntry = 23997;
    constexpr uint32 kMoorabiEntry = 29305;
    constexpr uint32 kRemoveCurseSpell = 475;
    constexpr uint32 kIngvarDarkSmashSampleMs = 250;
    constexpr float kIngvarDarkSmashConeRadians = 1.04719755f;
    // 回放页（wow335 tools/runlab/replay.py）的怪采样半径：队员周围这么远的生物逐秒记位置。
    constexpr float kUnitSampleRange = 50.0f;

    // Alive or dead, any unit in range: a dead unit is reported once, the second after it was last seen alive.
    struct UnitInRangeCheck
    {
        WorldObject const* obj;
        float range;
        bool operator()(Unit* u) const { return obj->IsWithinDistInMap(u, range); }
    };
    struct DynObjInRangeCheck
    {
        WorldObject const* obj;
        float range;
        bool operator()(WorldObject* o) const { return o->IsDynamicObject() && obj->IsWithinDistInMap(o, range); }
    };

}

void AttemptObserver::Reset()
{
    _killSamples = 0;
    _wipeSamples = 0;
    _wipeGoneSamples = 0;
    _wipeClusterSamples = 0;
    _surrenderSamples = 0;
    _timeoutSamples = 0;
    _abortSamples = 0;
    _encounterResetSamples = 0;
    _scriptedStallSinceMs = 0;
    _lastPositionSampleMs = 0;
    _lastBossHpSampleMs = 0;
    _lastTankSampleMs = 0;
    _lastIngvarSmashSampleMs = 0;
    _ingvarSmashWindowObserved = false;
    _moorabiUnreachableObserved = false;
    _ingvarOverlappingMembers.clear();
    _ingvarObservedAxes.clear();
    _sampledUnits.clear();
    _auraState.clear();
    _cooldownEnds.clear();
    _ingvarAxeMemberStates.clear();
    _tankStrategies.clear();
    _tankActions.clear();
    _healerStrategies.clear();
    _healerActions.clear();
    _lastHealerSampleMs = 0;
    _lastThreatSampleMs = 0;
    _lastCurseSampleMs = 0;
}

void AttemptObserver::ResolveBoss(RunContext& ctx)
{
    ctx.boss = nullptr;
    if (!ctx.bossGuid || ctx.bots.empty())
        return;

    // 不能只看 bots[0]：坦克阵亡释放灵魂后在墓地地图，从它的地图找不到 boss，血量采样就停在旧值，
    // boss 随后被打死也判不出 Kill（run 451/4、486/2 都记成了 timeout）。用任何一个还在场景地图上的 bot 来找。
    uint32 const scenarioMap = ctx.scenario ? ctx.scenario->GetMapId() : 0;
    for (Player* bot : ctx.bots)
    {
        if (!bot)
            continue;
        Map* map = bot->GetMap();
        if (!map || (scenarioMap && map->GetId() != scenarioMap))
            continue;
        if (Creature* boss = map->GetCreature(ctx.bossGuid))
        {
            ctx.boss = boss;
            return;
        }
    }
}

// Read-only. Sampled at 1 Hz, so an aura that comes and goes inside one second is not seen.
void AttemptObserver::SampleAuras(Unit* unit, uint32 elapsedMs)
{
    auto& last = _auraState[unit->GetGUID()];
    std::unordered_map<uint32, std::pair<uint8, uint32>> now;
    for (auto const& [spellId, app] : unit->GetAppliedAuras())
    {
        Aura const* aura = app ? app->GetBase() : nullptr;
        if (!aura || aura->IsPassive() || aura->IsRemoved() || now.contains(spellId))
            continue;  // one row per spell id, whoever cast it
        uint8 const stacks = std::max<uint8>(1, aura->GetStackAmount());
        int32 const left = aura->GetDuration();
        uint32 const end = left < 0 ? 0 : elapsedMs + static_cast<uint32>(left);
        now[spellId] = {stacks, end};
        auto it = last.find(spellId);
        // same stacks and no later end than last time: nothing new (refreshing pushes the end out)
        if (it != last.end() && it->second.first == stacks && (end == 0 || end <= it->second.second + 1000))
            continue;
        CombatEvent e;
        e.type = CombatEventType::State;
        e.source = unit->GetGUID();
        e.target = aura->GetCasterGUID();
        e.spellId = spellId;
        e.value = stacks;
        e.detail = Acore::StringFormat("aura:on left={} max={} harmful={}", left, aura->GetMaxDuration(), !app->IsPositive());
        CombatEventBus::instance().Push(e);
    }
    for (auto const& [spellId, state] : last)
    {
        if (now.contains(spellId))
            continue;
        CombatEvent e;
        e.type = CombatEventType::State;
        e.source = unit->GetGUID();
        e.spellId = spellId;
        e.detail = "aura:off";
        CombatEventBus::instance().Push(e);
    }
    last = std::move(now);
}

void AttemptObserver::SampleCooldowns(Player* member)
{
    auto& last = _cooldownEnds[member->GetGUID()];
    uint32 const nowMs = getMSTime();
    auto const now = GameTime::GetSystemTime();
    for (auto const& [spellId, cd] : member->GetSpellHistory()->GetSpellCooldowns())
    {
        if (cd.OnHold || cd.CooldownEnd <= now)
            continue;
        uint32 const left =
            static_cast<uint32>(std::chrono::duration_cast<std::chrono::milliseconds>(cd.CooldownEnd - now).count());
        uint32 const end = nowMs + left;
        // The end is now derived from two clocks; a few ms of drift between samples is the same cooldown.
        auto it = last.find(spellId);
        if (it != last.end() && (it->second > end ? it->second - end : end - it->second) <= 50)
            continue;
        last[spellId] = end;
        CombatEvent e;
        e.type = CombatEventType::State;
        e.source = member->GetGUID();
        e.spellId = spellId;
        e.value = static_cast<int32>(left);
        e.detail = Acore::StringFormat("cd:left={} item={}", left, cd.ItemId);
        CombatEventBus::instance().Push(e);
    }
    std::erase_if(last, [nowMs](auto const& kv) { return kv.second <= nowMs; });
}

// The 1 Hz read-only samples (positions, resources, team stage, nearby units, boss state). Tick calls it; the
// runner also calls it while a checkpoint scenario clears its prerequisite packs and recovers, which used
// to leave the first minutes of a replay without anyone on the map. ctx.attemptElapsedMs drives the 1 Hz gate;
// when the runner rebases it for the boss fight the unsigned difference wraps and the next tick samples.
void AttemptObserver::SampleState(RunContext& ctx)
{
    // ---- 位置采样（B2-3）：每 kPositionSampleMs 记录全队 + boss 坐标 ----
    if (ctx.attemptElapsedMs - _lastPositionSampleMs >= kPositionSampleMs)
    {
        _lastPositionSampleMs = ctx.attemptElapsedMs;
        std::list<Creature*> axes;
        std::unordered_set<ObjectGuid> activeAxes;
        if (ctx.boss && ctx.boss->IsInWorld())
            ctx.boss->GetCreatureListWithEntryInGrid(axes, kIngvarThrowEntry, 100.0f);
        for (Creature* axe : axes)
        {
            if (!axe || !axe->IsAlive())
                continue;

            ObjectGuid const axeGuid = axe->GetGUID();
            activeAxes.insert(axeGuid);
            CombatEvent axeLifecycle;
            axeLifecycle.type = CombatEventType::State;
            axeLifecycle.source = axeGuid;
            axeLifecycle.target = ctx.bossGuid;
            axeLifecycle.actorEntry = kIngvarThrowEntry;
            axeLifecycle.value = static_cast<int32>(axe->GetMapId());
            axeLifecycle.detail = Acore::StringFormat(
                "ingvar_axe_lifecycle:state={} axe={} boss_dist={:.2f} moving={} pos={:.2f},{:.2f},{:.2f}",
                _ingvarObservedAxes.contains(axeGuid) ? "active" : "observed", axeGuid.ToString(),
                axe->GetDistance2d(ctx.boss), axe->isMoving(), axe->GetPositionX(), axe->GetPositionY(),
                axe->GetPositionZ());
            CombatEventBus::instance().Push(axeLifecycle);
        }
        for (ObjectGuid const& axeGuid : _ingvarObservedAxes)
        {
            if (activeAxes.contains(axeGuid))
                continue;

            CombatEvent axeLifecycle;
            axeLifecycle.type = CombatEventType::State;
            axeLifecycle.source = axeGuid;
            axeLifecycle.target = ctx.bossGuid;
            axeLifecycle.actorEntry = kIngvarThrowEntry;
            axeLifecycle.value = static_cast<int32>(ctx.boss ? ctx.boss->GetMapId() : 0);
            axeLifecycle.detail = Acore::StringFormat("ingvar_axe_lifecycle:state=gone axe={}", axeGuid.ToString());
            CombatEventBus::instance().Push(axeLifecycle);
        }
        _ingvarObservedAxes = std::move(activeAxes);
        if (ctx.scenario && ctx.boss && ctx.boss->IsInWorld())
            for (uint32 entry : ctx.scenario->GetObserveEntries())
            {
                std::list<Creature*> tracked;
                ctx.boss->GetCreatureListWithEntryInGrid(tracked, entry, 200.0f);
                for (Creature* creature : tracked)
                {
                    if (!creature)
                        continue;
                    CombatEvent observed;
                    observed.type = CombatEventType::State;
                    observed.source = creature->GetGUID();
                    observed.actorEntry = entry;
                    observed.value = static_cast<int32>(creature->GetHealthPct());
                    Unit* victim = creature->GetVictim();
                    uint64 t1Guid = 0, t2Guid = 0;
                    float t1 = 0.0f, t2 = 0.0f;
                    uint32 rank = 0;
                    for (ThreatReference const* ref : creature->GetThreatMgr().GetSortedThreatList())
                    {
                        if (rank == 0) { t1Guid = ref->GetVictim()->GetGUID().GetCounter(); t1 = ref->GetThreat(); }
                        else if (rank == 1) { t2Guid = ref->GetVictim()->GetGUID().GetCounter(); t2 = ref->GetThreat(); }
                        else
                            break;
                        ++rank;
                    }
                    observed.detail = Acore::StringFormat("observe:entry={} pos={:.2f},{:.2f},{:.2f} home_dist={:.1f} "
                        "victim={} alive={} combat={} t1={}:{:.0f} t2={}:{:.0f} stunned={}", entry,
                        creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(),
                        creature->GetHomePosition().GetExactDist(creature), victim ? victim->GetGUID().GetCounter() : 0,
                        creature->IsAlive(), creature->IsInCombat(), t1Guid, t1, t2Guid, t2,
                        creature->HasUnitState(UNIT_STATE_STUNNED));
                    CombatEventBus::instance().Push(observed);
                }
            }
        // 队伍阶段（只读，1 Hz）：给每条 `pos:`/`resource:` 采样一个「此刻队伍处于什么阶段」的标签。
        // 2026-10-11/12 的教训：分析里反复把「全灭之后、bot 已自动复活并跑去墓地」的那段快照当成战斗
        // 快照，于是把「复活期间承伤 90k、治疗 12k」读成「治疗跟不上」，一天里同一个错犯了 7 次。
        // 根因是观察层根本没有阶段信号：AttemptRunner 的 wipe 判定要求 `none_of(IsAlive)`，而 bot 死后
        // 释放灵魂的速度很快，那「全灭的一瞬」经常被跳过，所以 run 还能再记一两分钟才收尾。
        // 这里只回读现成的 IsAlive/IsInCombat，不驱动任何行为；逐秒输出让查库时能一句话圈出战斗窗口。
        {
            size_t aliveCount = 0;
            size_t inCombatCount = 0;
            for (Player* stageMember : ctx.bots)
            {
                if (!stageMember)
                    continue;
                if (stageMember->IsAlive())
                    ++aliveCount;
                if (stageMember->IsAlive() && stageMember->IsInCombat())
                    ++inCombatCount;
            }
            char const* stage = aliveCount == 0 ? "all_dead" : inCombatCount == 0 ? "out_of_combat" : "fighting";
            CombatEvent team;
            team.type = CombatEventType::State;
            team.source = ctx.bots.empty() || !ctx.bots.front() ? ObjectGuid::Empty : ctx.bots.front()->GetGUID();
            team.value = static_cast<int32>(inCombatCount);
            team.detail = Acore::StringFormat("team_stage:{} alive={}/{} in_combat={}", stage, aliveCount,
                                              ctx.bots.size(), inCombatCount);
            CombatEventBus::instance().Push(team);
        }
        // 怪的位置采样（只读，1 Hz）：回放页要看怪怎么走、在打谁、什么时候死。现有数据只有开怪、
        // 卡战斗、击杀那几个瞬间有怪的坐标，中间整段空白。这里逐秒记队员 kUnitSampleRange 码内
        // 对队伍敌对或正在战斗的生物（护送 NPC 如布莱恩也算），同一只一秒只记一次；死亡只补记一条。
        // 不读写任何 bot 策略。
        {
            std::unordered_set<ObjectGuid> aliveNow;
            for (Player* member : ctx.bots)
            {
                if (!member || !member->IsInWorld())
                    continue;

                // The rider's health cannot tell a dead Oculus drake from a voluntary dismount.
                Unit* const drake = member->GetMapId() == MAP_THE_OCULUS ? member->GetVehicleBase() : nullptr;
                if (drake)
                    CombatEventBus::instance().TrackUnit(drake->GetGUID());

                std::list<Unit*> nearby;
                UnitInRangeCheck check{member, kUnitSampleRange};
                Acore::UnitListSearcher<UnitInRangeCheck> searcher(member, nearby, check);
                Cell::VisitObjects(member, searcher, kUnitSampleRange);
                for (Unit* unit : nearby)
                {
                    Creature* creature = unit ? unit->ToCreature() : nullptr;
                    if (!creature || creature->IsTotem() ||
                        (creature != drake && creature->GetCharmerOrOwnerGUID().IsPlayer()) ||
                        aliveNow.contains(creature->GetGUID()))
                        continue;
                    bool const alive = creature->IsAlive();
                    // invisible trigger NPCs often carry a boss's ground effect as an aura: sampled for it
                    bool const auraTrigger = alive && creature->IsTrigger() && !creature->GetAppliedAuras().empty();
                    if (alive ? creature != drake && !creature->IsInCombat() && !creature->IsHostileTo(member) &&
                                    !auraTrigger
                              : !_sampledUnits.contains(creature->GetGUID()))
                        continue;
                    if (alive)
                    {
                        aliveNow.insert(creature->GetGUID());
                        SampleAuras(creature, ctx.attemptElapsedMs);
                    }
                    else
                        _sampledUnits.erase(creature->GetGUID());  // dead: reported once
                    std::string threat;  // top two of the threat list: tells "no taunt" from "taunted, then out-threatened"
                    if (alive && creature->IsInCombat())
                    {
                        uint32 rank = 0;
                        for (ThreatReference const* ref : creature->GetThreatMgr().GetSortedThreatList())
                        {
                            if (++rank > 2)
                                break;
                            threat += Acore::StringFormat(" t{}={}:{:.0f}", rank, ref->GetVictim()->GetGUID().GetCounter(), ref->GetThreat());
                        }
                    }

                    Spell const* spell = creature->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                    if (!spell)
                        spell = creature->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
                    CombatEvent sample;
                    sample.type = CombatEventType::State;
                    sample.source = creature->GetGUID();
                    sample.actorEntry = creature->GetEntry();
                    sample.value = static_cast<int32>(creature->GetMapId());
                    if (Unit* victim = creature->GetVictim())
                        sample.target = victim->GetGUID();
                    sample.detail = Acore::StringFormat(
                        "unit:pos={:.2f},{:.2f},{:.2f} o={:.2f} hp={}/{} alive={} combat={} hostile={} casting={}{}",
                        creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(),
                        creature->GetOrientation(), creature->GetHealth(), creature->GetMaxHealth(), alive,
                        creature->IsInCombat(), creature->IsHostileTo(member),
                        spell && spell->m_spellInfo ? spell->m_spellInfo->Id : 0, threat);
                    if (creature == drake)
                        sample.detail += Acore::StringFormat(" rider={}", member->GetGUID().GetCounter());

                    CombatEventBus::instance().Push(sample);
                }
            }
            for (ObjectGuid const& guid : aliveNow)
                _sampledUnits.insert(guid);
            // a unit out of range or dead starts over: its auras are reported afresh when it is sampled again
            std::erase_if(_auraState, [&](auto const& kv)
            {
                return kv.first.IsCreatureOrVehicle() && !aliveNow.contains(kv.first);
            });

            // ground effects (spell dynamic objects: consecration, blizzard, a boss's pool), each once a second
            std::unordered_set<ObjectGuid> aoeSeen;
            for (Player* member : ctx.bots)
            {
                if (!member || !member->IsInWorld())
                    continue;
                std::list<WorldObject*> objects;
                DynObjInRangeCheck check{member, kUnitSampleRange};
                Acore::WorldObjectListSearcher<DynObjInRangeCheck> searcher(member, objects, check, GRID_MAP_TYPE_MASK_DYNAMICOBJECT);
                Cell::VisitObjects(member, searcher, kUnitSampleRange);
                for (WorldObject* object : objects)
                {
                    DynamicObject* dyn = object ? object->ToDynObject() : nullptr;
                    if (!dyn || !aoeSeen.insert(dyn->GetGUID()).second)
                        continue;
                    CombatEvent aoe;
                    aoe.type = CombatEventType::State;
                    aoe.source = dyn->GetCasterGUID();
                    aoe.spellId = dyn->GetSpellId();
                    aoe.value = static_cast<int32>(dyn->GetMapId());
                    aoe.detail = Acore::StringFormat("aoe:id={} pos={:.2f},{:.2f},{:.2f} r={:.1f} left={}", dyn->GetGUID().GetCounter(),
                        dyn->GetPositionX(), dyn->GetPositionY(), dyn->GetPositionZ(), dyn->GetRadius(), dyn->GetDuration());
                    CombatEventBus::instance().Push(aoe);
                }
            }
        }
        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld())
                continue;
            // Fall detection (read only): a bot 4+ yd lower than a second ago - what moved it there.
            {
                auto const prev = _lastSampleZ.find(member->GetGUID());
                float const z = member->GetPositionZ();
                if (prev != _lastSampleZ.end() && prev->second - z > 4.0f && member->IsAlive())
                {
                    PlayerbotAI* fallAi = GET_PLAYERBOT_AI(member);
                    LastMovement* lastMove = fallAi ?
                        &fallAi->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get() : nullptr;
                    float const floorZ = member->GetMap()->GetHeight(member->GetPhaseMask(), member->GetPositionX(),
                        member->GetPositionY(), prev->second + 2.0f, true, 50.0f);
                    bool const splineActive = !member->movespline->Finalized();
                    G3D::Vector3 const dest = splineActive ? member->movespline->FinalDestination() : G3D::Vector3();
                    CombatEvent fall;
                    fall.type = CombatEventType::State;
                    fall.source = member->GetGUID();
                    fall.detail = Acore::StringFormat("fall_detect:pos={:.2f},{:.2f},{:.2f} prev_z={:.2f} floor_z={:.2f} "
                        "motion_type={} spline={} spline_dest={:.2f},{:.2f},{:.2f} falling_flag={} "
                        "last_move=({:.2f},{:.2f},{:.2f}) issuer={} age_ms={}",
                        member->GetPositionX(), member->GetPositionY(), z, prev->second, floorZ,
                        uint32(member->GetMotionMaster()->GetCurrentMovementGeneratorType()), splineActive,
                        dest.x, dest.y, dest.z, member->HasUnitMovementFlag(MOVEMENTFLAG_FALLING),
                        lastMove ? lastMove->lastMoveToX : 0.0f, lastMove ? lastMove->lastMoveToY : 0.0f,
                        lastMove ? lastMove->lastMoveToZ : 0.0f, lastMove ? lastMove->issuer : std::string("-"),
                        lastMove ? getMSTimeDiff(lastMove->msTime, getMSTime()) : 0);
                    // First sample of a drop (still above the old floor): replay the path search to the requested
                    // point and record where the navmesh projects it and what the ground search returns from there.
                    if (lastMove && floorZ > prev->second - 3.0f)
                    {
                        float const reqX = lastMove->lastMoveToX, reqY = lastMove->lastMoveToY, reqZ = lastMove->lastMoveToZ;
                        Map* map = member->GetMap();
                        uint32 const phase = member->GetPhaseMask();
                        PathGenerator path(member);
                        path.CalculatePath(member->GetPositionX(), member->GetPositionY(), prev->second, reqX, reqY, reqZ, false);
                        PathRouteDiagnostics const diag = path.GetRouteDiagnostics();
                        std::string points;
                        for (G3D::Vector3 const& point : path.GetPath())
                            points += Acore::StringFormat("{:.1f},", point.z);
                        fall.detail += Acore::StringFormat(" | probe: path_type=0x{:X} points_z={} end_poly={} end_nav_z={:.2f} "
                            "end_expanded={} start_nav_z={:.2f} ground_req+2={:.2f} ground_req+5={:.2f} ground_req+10={:.2f} "
                            "collision_h={:.2f}",
                            uint32(path.GetPathType()), points, uint64(diag.end.polyRef), diag.end.closestPoint.z,
                            diag.end.usedExpandedQuery, diag.start.closestPoint.z,
                            map->GetHeight(phase, reqX, reqY, reqZ + 2.0f, true, 50.0f),
                            map->GetHeight(phase, reqX, reqY, reqZ + 5.0f, true, 50.0f),
                            map->GetHeight(phase, reqX, reqY, reqZ + 10.0f, true, 50.0f), member->GetCollisionHeight());
                    }
                    CombatEventBus::instance().Push(fall);
                    LOG_INFO("raidtest", "AttemptObserver: {} {}", member->GetName(), fall.detail);
                }
                _lastSampleZ[member->GetGUID()] = z;
            }
            CombatEvent pos;
            pos.type = CombatEventType::State;
            pos.source = member->GetGUID();
            pos.value = static_cast<int32>(member->GetMapId());
            pos.detail = Acore::StringFormat("pos:{:.2f},{:.2f},{:.2f}",
                member->GetPositionX(), member->GetPositionY(), member->GetPositionZ());
            CombatEventBus::instance().Push(pos);
            SampleAuras(member, ctx.attemptElapsedMs);
            SampleCooldowns(member);

            // 只读资源采样：`boss_start_roster` 只有开怪那一刻的法力，无法区分
            // 「治疗吞吐不足」与「治疗目标优先级不对」。这里按同一 1 秒节拍记录每
            // 名成员的生命与力量池，不读取也不驱动任何 playerbot 策略。
            CombatEvent resource;
            resource.type = CombatEventType::State;
            resource.source = member->GetGUID();
            resource.value = static_cast<int32>(member->GetMapId());
            Powers const powerType = member->getPowerType();
            // 读条占用：`PlayerbotAI::UpdateAI` 在自身施法处于 SPELL_STATE_PREPARING 时
            // 直接 return，那几个 tick 触发器与动作一个都不求值。run533 的治疗在死前
            // 4 秒 + 3 秒两段 `no actions executed`，怀疑就是被自己的长读条锁住，
            // 但现有采样里没有任何字段能把"读条中"和"没事做"区分开。这里只回读现成状态。
            uint32 castingSpell = 0;
            int32 castingLeftMs = 0;
            for (uint8 slot = 0; slot < CURRENT_MAX_SPELL; ++slot)
            {
                Spell* spell = member->GetCurrentSpell(static_cast<CurrentSpellTypes>(slot));
                if (!spell)
                    continue;
                if (spell->getState() != SPELL_STATE_PREPARING && spell->getState() != SPELL_STATE_CASTING)
                    continue;
                castingSpell = spell->m_spellInfo ? spell->m_spellInfo->Id : 0;
                castingLeftMs = spell->GetCastTimeRemaining();
                break;
            }
            // 只读探针：这一秒该 bot 的 "main tank" 取值解不解得出来。
            // PartyMemberValue::Check 把视线当候选过滤条件，看不见坦克时这个值是空，
            // 于是所有 `if (!mainTank) return false;` 的行为（嫁祸/消失/隐形/渐隐、
            // 给坦克的 buff、以及共享层"追敌不离主坦"那道护栏）整组静默跳过。
            // 先量这一条到底有多少秒，再决定值不值得改取值。
            int mainTankResolved = -1;  // -1 = 没有 bot AI，无法采样
            if (PlayerbotAI* memberAI = GET_PLAYERBOT_AI(member))
                mainTankResolved = memberAI->GetAiObjectContext()->GetValue<Unit*>("main tank")->Get() ? 1 : 0;

            resource.detail = Acore::StringFormat(
                "resource:hp={}/{} power_type={} power={}/{} in_combat={} alive={} casting={} left_ms={} mt={}",
                member->GetHealth(), member->GetMaxHealth(), static_cast<uint32>(powerType),
                member->GetPower(powerType), member->GetMaxPower(powerType), member->IsInCombat(),
                member->IsAlive(), castingSpell, castingLeftMs, mainTankResolved);
            CombatEventBus::instance().Push(resource);

            // 死亡后角色可能已 worldport 到墓地；该位置与上层实例里的临时斧没有
            // 同一空间语义，不能把跨地图距离写成「离开暗影斧」。
            if (!ctx.boss || member->GetMap() != ctx.boss->GetMap())
            {
                _ingvarAxeMemberStates.erase(member->GetGUID());
                continue;
            }

            Creature* nearestAxe = nullptr;
            for (Creature* axe : axes)
                if (axe && axe->IsAlive() && (!nearestAxe || member->GetDistance2d(axe) < member->GetDistance2d(nearestAxe)))
                    nearestAxe = axe;

            auto const lastHeal = CombatEventBus::instance().GetLastHealRelMs(member->GetGUID());
            auto const describeAxeMember = [&](char const* state, ObjectGuid const& axeGuid, float distance)
            {
                PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
                std::string lastAction = ai ? ai->HandleRemoteCommand("action") : "no_ai";
                if (lastAction.size() > 80)
                    lastAction.resize(80);
                CombatEvent loop;
                loop.type = CombatEventType::State;
                loop.source = member->GetGUID();
                loop.target = axeGuid;
                loop.actorEntry = kIngvarThrowEntry;
                loop.value = static_cast<int32>(member->GetMapId());
                loop.detail = Acore::StringFormat(
                    "ingvar_axe_loop:state={} axe={} dist={:.2f} moving={} alive={} hp={}/{} last_heal_ms={} last_action={}",
                    state, axeGuid.GetCounter(), distance, member->isMoving(), member->IsAlive(), member->GetHealth(),
                    member->GetMaxHealth(), lastHeal ? Acore::StringFormat("{}", *lastHeal) : "none", lastAction);
                CombatEventBus::instance().Push(loop);
            };

            auto state = _ingvarAxeMemberStates.find(member->GetGUID());
            if (!nearestAxe)
            {
                if (state != _ingvarAxeMemberStates.end())
                {
                    describeAxeMember("axe_lost", state->second.axeGuid, -1.0f);
                    _ingvarAxeMemberStates.erase(state);
                }
                continue;
            }

            float const axeDistance = member->GetDistance2d(nearestAxe);
            ObjectGuid const axeGuid = nearestAxe->GetGUID();
            if (state == _ingvarAxeMemberStates.end() || state->second.axeGuid != axeGuid)
            {
                if (state != _ingvarAxeMemberStates.end())
                    describeAxeMember("axe_changed", state->second.axeGuid, axeDistance);
                state = _ingvarAxeMemberStates.insert_or_assign(member->GetGUID(),
                    IngvarAxeMemberState{axeGuid}).first;
            }

            IngvarAxeMemberState& axeMember = state->second;
            bool const withinTwenty = axeDistance <= 20.0f;
            bool const withinSeven = axeDistance <= 7.0f;
            bool const withinOne = axeDistance <= 1.0f;
            if (withinTwenty && !axeMember.withinTwenty)
                describeAxeMember("seen_20", axeGuid, axeDistance);
            if (withinSeven && !axeMember.withinSeven)
                describeAxeMember("entered_7", axeGuid, axeDistance);
            if (withinOne && !axeMember.withinOne)
                describeAxeMember("entered_1", axeGuid, axeDistance);
            if (!withinOne && axeMember.withinOne)
                describeAxeMember("left_1", axeGuid, axeDistance);
            if (!withinSeven && axeMember.withinSeven)
                describeAxeMember("left_7", axeGuid, axeDistance);
            axeMember.withinTwenty = withinTwenty;
            axeMember.withinSeven = withinSeven;
            axeMember.withinOne = withinOne;

            if (nearestAxe)
            {
                CombatEvent axeState;
                axeState.type = CombatEventType::State;
                axeState.source = member->GetGUID();
                axeState.target = nearestAxe->GetGUID();
                axeState.actorEntry = kIngvarThrowEntry;
                axeState.value = static_cast<int32>(member->GetMapId());
                axeState.detail = Acore::StringFormat(
                    "ingvar_axe_member:axe={} dist={:.2f} moving={} alive={} hp={}",
                    nearestAxe->GetGUID().GetCounter(), member->GetDistance2d(nearestAxe),
                    member->isMoving(), member->IsAlive(), member->GetHealth());
                CombatEventBus::instance().Push(axeState);
            }
        }
        if (ctx.boss && ctx.boss->IsInWorld())
        {
            CombatEvent bossPos;
            bossPos.type = CombatEventType::State;
            bossPos.source = ctx.boss->GetGUID();
            bossPos.actorEntry = ctx.scenario ? ctx.scenario->GetBossEntry() : 0;
            bossPos.value = static_cast<int32>(ctx.boss->GetMapId());
            bossPos.detail = Acore::StringFormat("pos:{:.2f},{:.2f},{:.2f}",
                ctx.boss->GetPositionX(), ctx.boss->GetPositionY(), ctx.boss->GetPositionZ());
            CombatEventBus::instance().Push(bossPos);

            // run55: 未正式脱战也可能因无法追到目标而拒绝攻击；与位置同频采样。
            CombatEvent status;
            status.type = CombatEventType::State;
            status.source = ctx.bossGuid;
            status.actorEntry = bossPos.actorEntry;
            if (Unit* victim = ctx.boss->GetVictim())
                status.target = victim->GetGUID();
            // 仇恨/战斗关系：阿努巴拉克潜地复位时全员脱战，需要看玩家与 boss 的战斗引用何时断开。
            uint32 threatAll = 0, threatOnline = 0, membersWithBoss = 0;
            for (ThreatReference const* ref : ctx.boss->GetThreatMgr().GetUnsortedThreatList())
            {
                ++threatAll;
                if (ref->IsOnline())
                    ++threatOnline;
            }
            for (Player* member : ctx.bots)
                if (member && member->IsInWorld() && member->GetMap() == ctx.boss->GetMap() &&
                    member->IsInCombatWith(ctx.boss))
                    ++membersWithBoss;
            status.detail = Acore::StringFormat(
                "boss_state:combat={} evade={} unreachable={} evading_attacks={} regen={} unreachable_guid={} "
                "engaged={} threat={}/{} members_with_boss={} threatened_by_me={} flags=0x{:X} "
                "pos={:.2f},{:.2f},{:.2f} victim={}",
                ctx.boss->IsInCombat(), ctx.boss->IsInEvadeMode(), ctx.boss->CanNotReachTarget(),
                ctx.boss->IsEvadingAttacks(), ctx.boss->IsNotReachableAndNeedRegen(),
                ctx.boss->GetCannotReachTarget().GetCounter(), ctx.boss->IsEngaged(), threatOnline, threatAll,
                membersWithBoss, ctx.boss->GetThreatMgr().GetThreatenedByMeList().size(), ctx.boss->GetUnitFlags(),
                ctx.boss->GetPositionX(), ctx.boss->GetPositionY(), ctx.boss->GetPositionZ(),
                ctx.boss->GetVictim() ? ctx.boss->GetVictim()->GetGUID().GetCounter() : 0);
            CombatEventBus::instance().Push(status);
        }
    }
}

AttemptResult AttemptObserver::Tick(RunContext& ctx, uint32 diff)
{
    ctx.attemptElapsedMs += diff;
    ResolveBoss(ctx);

    if (ctx.bots.empty())
        return AttemptResult::Ongoing;   // 无 raid 成员可判定（防御：不应发生）

    // Record only the transition into an implausible non-tank overlap. The
    // Smash-window samples alone cannot say whether a bot arrived there by
    // chase, a point move, or an already stationary position.
    if (ctx.boss && ctx.boss->GetEntry() == kIngvarEntry)
    {
        bool const darkSmash = ctx.boss->GetDisplayId() == kIngvarUndeadDisplayId;
        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld() || member->GetMap() != ctx.boss->GetMap())
                continue;

            PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
            bool const overlap = ai && !ai->IsTank(member) && member->GetExactDist2d(ctx.boss) < 1.0f;
            if (!overlap)
            {
                _ingvarOverlappingMembers.erase(member->GetGUID());
                continue;
            }

            if (!_ingvarOverlappingMembers.insert(member->GetGUID()).second)
                continue;

            LastMovement& lastMove = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = member->GetGUID();
            state.target = ctx.boss->GetGUID();
            state.actorEntry = kIngvarEntry;
            state.detail = Acore::StringFormat(
                "ingvar_boss_overlap:phase={} dist={:.2f} moving={} motion_type={} front_60={} behind_boss={} hp={} "
                "last_move=({:.2f},{:.2f},{:.2f}) priority={} age_ms={}",
                darkSmash ? "p2" : "p1", member->GetExactDist2d(ctx.boss), member->isMoving(),
                uint32(member->GetMotionMaster()->GetCurrentMovementGeneratorType()),
                ctx.boss->HasInArc(kIngvarDarkSmashConeRadians, member), ctx.boss->isInBack(member), member->GetHealth(),
                lastMove.lastMoveToX, lastMove.lastMoveToY, lastMove.lastMoveToZ, uint32(lastMove.priority),
                getMSTimeDiff(lastMove.msTime, getMSTime()));
            CombatEventBus::instance().Push(state);
        }
    }

    // The normal boss-state sample shows that a target is unreachable, but not
    // whether TargetedMovementGenerator rejected the target's accessibility
    // state or a separate mmap route. Record both once per transition. This is
    // observation only: PathGenerator is never handed to a MotionMaster.
    bool const moorabiUnreachable = ctx.boss && ctx.boss->GetEntry() == kMoorabiEntry &&
        ctx.boss->CanNotReachTarget();
    if (!moorabiUnreachable)
        _moorabiUnreachableObserved = false;
    else if (!_moorabiUnreachableObserved)
    {
        _moorabiUnreachableObserved = true;
        Unit* victim = ctx.boss->GetVictim();
        if (victim && victim->IsInWorld() && victim->GetMap() == ctx.boss->GetMap())
        {
            PathGenerator path(ctx.boss);
            bool const pathCalculated = path.CalculatePath(victim->GetPositionX(), victim->GetPositionY(),
                victim->GetPositionZ(), false);
            G3D::Vector3 const& actualEnd = path.GetActualEndPosition();
            PathRouteDiagnostics const diagnostics = path.GetRouteDiagnostics();
            LiquidStatus const victimLiquid = victim->GetLiquidData().Status;

            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = ctx.boss->GetGUID();
            state.target = victim->GetGUID();
            state.actorEntry = kMoorabiEntry;
            state.detail = Acore::StringFormat(
                "moorabi_unreachable_probe: accessible={} can_attack={} dist2d={:.2f} dz={:.2f} "
                "boss_motion={} victim_motion={} boss_transport={} victim_transport={} liquid=0x{:X} "
                "water={} falling={} boss_walk={} boss_fly={} path_calculated={} path_type=0x{:X} "
                "actual_end={:.2f},{:.2f},{:.2f} tiles={}/{} projections={}/{} find_path=0x{:08X} "
                "component={}",
                victim->isInAccessiblePlaceFor(ctx.boss), ctx.boss->CanCreatureAttack(victim, true),
                ctx.boss->GetExactDist2d(victim), std::fabs(ctx.boss->GetPositionZ() - victim->GetPositionZ()),
                uint32(ctx.boss->GetMotionMaster()->GetCurrentMovementGeneratorType()),
                uint32(victim->GetMotionMaster()->GetCurrentMovementGeneratorType()), ctx.boss->GetTransport() != nullptr,
                victim->GetTransport() != nullptr, uint32(victimLiquid), victim->IsInWater(), victim->IsFalling(),
                ctx.boss->CanWalk(), ctx.boss->CanFly(), pathCalculated, uint32(path.GetPathType()), actualEnd.x, actualEnd.y,
                actualEnd.z, diagnostics.startTileLoaded, diagnostics.endTileLoaded, uint64(diagnostics.start.polyRef),
                uint64(diagnostics.end.polyRef), diagnostics.findPathStatus,
                diagnostics.endReachable ? "connected" : (diagnostics.connectivitySearchCapped ? "capped" : "disconnected"));
            CombatEventBus::instance().Push(state);
        }
    }

    // Ingvar 的脚本只在猛击读条窗口把 Boss root 3.75 秒。每个窗口只采一次全队的
    // 站位事实，供核对 59709 的实际受击者；不调用 playerbot trigger/action，避免
    // 观察器改变策略决策。
    bool const ingvarSmashWindow = ctx.boss && ctx.boss->GetEntry() == kIngvarEntry &&
        ctx.boss->HasUnitState(UNIT_STATE_ROOT);
    if (!ingvarSmashWindow)
        _ingvarSmashWindowObserved = false;
    else if (!_ingvarSmashWindowObserved)
    {
        _ingvarSmashWindowObserved = true;
        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld() || member->GetMap() != ctx.boss->GetMap())
                continue;

            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = member->GetGUID();
            state.target = ctx.boss->GetGUID();
            state.actorEntry = kIngvarEntry;
            state.value = static_cast<int32>(member->GetMapId());
            state.detail = Acore::StringFormat(
                "ingvar_smash_window:dist={:.2f} behind_boss={} moving={} alive={} hp={}",
                member->GetDistance2d(ctx.boss), ctx.boss->isInBack(member), member->isMoving(),
                member->IsAlive(), member->GetHealth());
            CombatEventBus::instance().Push(state);
        }
    }

    // 只读记录每次 P1/P2 猛击的 60 度前锥与成员响应。英雄难度 runtime spell
    // 不会全程保留在 current-spell slots；无目标施法记录的 dst 只是 Boss 坐标，
    // 不是地面危险区，因此缺少 Spell dst 时显式标记。每 250ms 采样至 root
    // 窗口结束，区分「前锥内未规避」「触发后不能移动」及「已绕背仍受击」。
    if (ctx.boss && ctx.boss->GetEntry() == kIngvarEntry &&
        ctx.boss->HasUnitState(UNIT_STATE_ROOT))
    {
        bool const darkSmash = ctx.boss->GetDisplayId() == kIngvarUndeadDisplayId;
        uint32 const baseSpell = darkSmash ? kIngvarDarkSmashSpell : kIngvarSmashSpell;
        uint32 const heroicSpell = darkSmash ? kIngvarDarkSmashHeroicSpell : kIngvarSmashHeroicSpell;
        Spell* smash = ctx.boss->FindCurrentSpellBySpellId(heroicSpell);
        if (!smash)
            smash = ctx.boss->FindCurrentSpellBySpellId(baseSpell);
        bool const hasSpellDestination = smash && smash->m_targets.HasDst();
        Position destination = ctx.boss->GetPosition();
        if (hasSpellDestination)
            destination = *smash->m_targets.GetDstPos();
        if (ctx.attemptElapsedMs - _lastIngvarSmashSampleMs >= kIngvarDarkSmashSampleMs)
        {
            _lastIngvarSmashSampleMs = ctx.attemptElapsedMs;
            for (Player* member : ctx.bots)
            {
                if (!member || !member->IsInWorld() || member->GetMap() != ctx.boss->GetMap())
                    continue;

                PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
                float lastMoveX = 0.0f;
                float lastMoveY = 0.0f;
                float lastMoveZ = 0.0f;
                uint32 lastMovePriority = 0;
                uint32 lastMoveAgeMs = 0;
                if (ai)
                {
                    LastMovement& lastMove = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
                    lastMoveX = lastMove.lastMoveToX;
                    lastMoveY = lastMove.lastMoveToY;
                    lastMoveZ = lastMove.lastMoveToZ;
                    lastMovePriority = uint32(lastMove.priority);
                    lastMoveAgeMs = getMSTimeDiff(lastMove.msTime, getMSTime());
                }
                CombatEvent state;
                state.type = CombatEventType::State;
                state.source = member->GetGUID();
                state.target = ctx.boss->GetGUID();
                state.actorEntry = kIngvarEntry;
                state.spellId = heroicSpell;
                state.value = static_cast<int32>(member->GetMapId());
                state.detail = Acore::StringFormat(
                    "ingvar_{}smash_cast:dst_source={} dst={:.2f},{:.2f},{:.2f} dst_dist={:.2f} "
                    "front_60={} moving={} can_move={} alive={} hp={} tank={} boss_o={:.2f} "
                    "last_move=({:.2f},{:.2f},{:.2f}) priority={} age_ms={}",
                    darkSmash ? "dark_" : "",
                    hasSpellDestination ? "spell" : "boss_fallback", destination.GetPositionX(),
                    destination.GetPositionY(), destination.GetPositionZ(),
                    member->GetDistance2d(destination.GetPositionX(), destination.GetPositionY()),
                    ctx.boss->HasInArc(kIngvarDarkSmashConeRadians, member),
                    member->isMoving(), ai && ai->CanMove(),
                    member->IsAlive(), member->GetHealth(), ai && ai->IsTank(member), ctx.boss->GetOrientation(),
                    lastMoveX, lastMoveY, lastMoveZ, lastMovePriority, lastMoveAgeMs);
                CombatEventBus::instance().Push(state);
            }
        }
    }

    // 只读诊断：开局15秒加密采样，此后每秒。避免调用可能改变决策的 isUseful/CheckCast。
    uint32 const tankInterval = ctx.attemptElapsedMs <= 15000 ? 250 : 1000;
    if (ctx.attemptElapsedMs - _lastTankSampleMs >= tankInterval)
    {
        _lastTankSampleMs = ctx.attemptElapsedMs;
        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
            if (!ai || (member != ctx.bots.front() && !ai->IsTank(member)))
                continue;
            Unit* target = ai->GetAiObjectContext()->GetValue<Unit*>("current target")->Get();
            Unit* victim = member->GetVictim();
            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = member->GetGUID();
            if (target)
                state.target = target->GetGUID();
            state.value = static_cast<int32>(member->GetMapId());
            state.detail = Acore::StringFormat(
                "tank_state:engine={} combat={} alive={} hp={} victim={} melee={} select={} moving={} tank={} mt={} "
                "explicit={} entry={} orientation={:.4f}",
                uint32(ai->GetState()), member->IsInCombat(), member->IsAlive(), member->GetHealth(),
                victim ? victim->GetGUID().GetCounter() : 0,
                member->HasUnitState(UNIT_STATE_MELEE_ATTACKING), member->GetTarget().GetCounter(),
                member->isMoving(), ai->IsTank(member), ai->IsMainTank(member), ai->IsExplicitMainTank(member),
                target && target->IsCreature() ? target->GetEntry() : 0, member->GetOrientation());
            CombatEventBus::instance().Push(state);

            if (ctx.boss && member->GetMap() == ctx.boss->GetMap())
            {
                state.detail = Acore::StringFormat("tank_range:boss_dist={:.3f} melee_range={} facing={} orientation={:.3f}",
                    member->GetDistance2d(ctx.boss), member->IsWithinMeleeRange(ctx.boss),
                    member->HasInArc(3.14159265f, ctx.boss), member->GetOrientation());
                CombatEventBus::instance().Push(state);
                Group* group = member->GetGroup();
                Group* lootGroup = ctx.boss->GetLootRecipientGroup();
                state.detail = Acore::StringFormat(
                    "tank_ownership:group={} registered={} loot_group={} has_loot={} tapped={} attack_tagged={} master={}",
                    group ? group->GetGUID().GetCounter() : 0,
                    group && sGroupMgr->GetGroupByGUID(group->GetGUID().GetCounter()) == group,
                    lootGroup ? lootGroup->GetGUID().GetCounter() : 0,
                    ctx.boss->hasLootRecipient(), ctx.boss->isTappedBy(member),
                    ai->HasStrategy("attack tagged", BOT_STATE_NON_COMBAT),
                    ai->GetMaster() ? ai->GetMaster()->GetGUID().GetCounter() : 0);
                CombatEventBus::instance().Push(state);
            }

            // detail列上限255；分片保存，避免动作历史/策略名被数据库截断。
            auto recordChanged = [&](char const* prefix, std::string const& text,
                                     std::unordered_map<uint64, std::string>& previous)
            {
                uint64 const guid = member->GetGUID().GetCounter();
                auto const found = previous.find(guid);
                if (found != previous.end() && found->second == text)
                    return;
                previous[guid] = text;
                for (std::size_t offset = 0; offset < std::max<std::size_t>(text.size(), 1); offset += 220)
                {
                    state.detail = Acore::StringFormat("{}:{}:{}", prefix, offset / 220, text.substr(offset, 220));
                    CombatEventBus::instance().Push(state);
                }
            };
            recordChanged("tank_strategies", ai->HandleRemoteCommand("strategy"), _tankStrategies);
            recordChanged("tank_actions", ai->HandleRemoteCommand("action"), _tankActions);
        }
    }

    // 只读诊断：治疗的引擎决策日志。与坦克块同频但完全独立，不改动既有 tank_* 证据。
    // HandleRemoteCommand("action") 只回读 Engine::lastAction 字符串，不触发 isUseful/CheckCast。
    // 需要 AiPlayerbot.LogInGroupOnly = 0，否则 lastAction 恒为空。
    if (ctx.attemptElapsedMs - _lastHealerSampleMs >= 1000)
    {
        _lastHealerSampleMs = ctx.attemptElapsedMs;
        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
            if (!ai || !ai->IsHeal(member))
                continue;

            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = member->GetGUID();
            state.value = static_cast<int32>(member->GetMapId());

            auto recordChangedHealer = [&](char const* prefix, std::string const& text,
                                           std::unordered_map<uint64, std::string>& previous)
            {
                uint64 const guid = member->GetGUID().GetCounter();
                auto const found = previous.find(guid);
                if (found != previous.end() && found->second == text)
                    return;
                previous[guid] = text;
                for (std::size_t offset = 0; offset < std::max<std::size_t>(text.size(), 1); offset += 220)
                {
                    state.detail = Acore::StringFormat("{}:{}:{}", prefix, offset / 220, text.substr(offset, 220));
                    CombatEventBus::instance().Push(state);
                }
            };
            recordChangedHealer("heal_strategies", ai->HandleRemoteCommand("strategy"), _healerStrategies);
            recordChangedHealer("heal_actions", ai->HandleRemoteCommand("action"), _healerActions);
        }
    }

    // 只读诊断：Woe Strike(59735) 是诅咒(Dispel=2)，只有法师的解除诅咒(475)能解。
    // 每秒记录「坦克身上有没有可解的诅咒」以及会解咒的成员自己的判据怎么回答，
    // 用来定位漏解发生在哪一层：aura 不在 / 判据说没有 / 判据说有但没提交动作。
    if (ctx.boss && ctx.boss->IsInWorld() &&
        ctx.attemptElapsedMs - _lastCurseSampleMs >= 1000)
    {
        _lastCurseSampleMs = ctx.attemptElapsedMs;
        for (Player* afflicted : ctx.bots)
        {
            if (!afflicted || !afflicted->IsInWorld() || !afflicted->IsAlive())
                continue;

            uint32 curseSpell = 0;
            int32 curseLeftMs = 0;
            Unit::VisibleAuraMap const* auras = afflicted->GetVisibleAuras();
            if (auras)
            {
                for (auto const& itr : *auras)
                {
                    if (!itr.second)
                        continue;
                    Aura* aura = itr.second->GetBase();
                    if (!aura || aura->IsPassive() || aura->IsRemoved())
                        continue;
                    SpellInfo const* info = aura->GetSpellInfo();
                    if (!info || info->Dispel != DISPEL_CURSE || info->IsPositive())
                        continue;
                    curseSpell = info->Id;
                    curseLeftMs = aura->GetDuration();
                    break;
                }
            }
            if (!curseSpell)
                continue;

            for (Player* curer : ctx.bots)
            {
                if (!curer || !curer->IsInWorld() || !curer->HasSpell(kRemoveCurseSpell))
                    continue;
                PlayerbotAI* curerAI = GET_PLAYERBOT_AI(curer);
                if (!curerAI)
                    continue;

                CombatEvent state;
                state.type = CombatEventType::State;
                state.source = curer->GetGUID();
                state.target = afflicted->GetGUID();
                state.spellId = curseSpell;
                state.value = curseLeftMs;
                state.detail = Acore::StringFormat(
                    "curse_watch:on={} spell={} left_ms={} sees={} curer_alive={} curer_move={} "
                    "cd={} dist={:.2f} hp={}/{} mana={}",
                    afflicted->GetGUID().GetCounter(), curseSpell, curseLeftMs,
                    curerAI->HasAuraToDispel(afflicted, DISPEL_CURSE),
                    curer->IsAlive(), curerAI->CanMove(),
                    curer->GetSpellHistory()->HasCooldown(kRemoveCurseSpell),
                    curer->GetDistance2d(afflicted),
                    curer->GetHealth(), curer->GetMaxHealth(),
                    curer->GetPower(POWER_MANA));
                // 直接问 bot 自己的取值上下文：触发器用的就是这个值。
                // 若 sees=true 而 picks=0，缺口在 PartyMemberValue::Check（距离/视线）；
                // 若 picks=坦克 guid 而仍不解，缺口在引擎侧（isUseful/isPossible/优先级）。
                Unit* picked = curerAI->GetAiObjectContext()
                                   ->GetValue<Unit*>("party member to dispel", uint32(DISPEL_CURSE))->Get();
                state.detail += Acore::StringFormat(
                    " picks={} los={} dist3d={:.2f} spell_dist2={:.1f}",
                    picked ? picked->GetGUID().GetCounter() : 0,
                    curer->IsWithinLOS(afflicted->GetPositionX(), afflicted->GetPositionY(),
                                       afflicted->GetPositionZ()),
                    curer->GetDistance(afflicted),
                    sPlayerbotAIConfig.SpellDistance * 2.0f);
                CombatEventBus::instance().Push(state);

                // 解咒者当前的引擎决策日志（需 AiPlayerbot.LogInGroupOnly = 0）。
                // detail 上限 255，分片保存。
                std::string const curerAction = curerAI->HandleRemoteCommand("action");
                for (std::size_t off = 0; off < std::max<std::size_t>(curerAction.size(), 1); off += 200)
                {
                    CombatEvent act;
                    act.type = CombatEventType::State;
                    act.source = curer->GetGUID();
                    act.target = afflicted->GetGUID();
                    act.detail = Acore::StringFormat("curse_action:{}:{}", off / 200,
                                                     curerAction.substr(off, 200));
                    CombatEventBus::instance().Push(act);
                }
            }
        }
    }

    // 只读诊断：boss 的当前目标与仇恨表前二，外加坦克/治疗的仇恨与距离。
    // 用来区分「治疗被 boss 咬住（仇恨问题）」与「治疗死于范围机制」。
    // GetLastVictim() 用缓存值、不触发重新选目标；GetSortedThreatList() 只读遍历。
    if (ctx.boss && ctx.boss->IsInWorld() &&
        ctx.attemptElapsedMs - _lastThreatSampleMs >= 1000)
    {
        _lastThreatSampleMs = ctx.attemptElapsedMs;
        ThreatManager const& mgr = ctx.boss->GetThreatMgr();

        Unit const* victim = ctx.boss->GetThreatMgr().GetLastVictim();
        uint64 t1Guid = 0, t2Guid = 0;
        float t1 = 0.0f, t2 = 0.0f;
        uint32 listSize = static_cast<uint32>(mgr.GetThreatListSize());
        uint32 rank = 0;
        for (ThreatReference const* ref : mgr.GetSortedThreatList())
        {
            if (!ref || !ref->GetVictim())
                continue;
            if (rank == 0) { t1Guid = ref->GetVictim()->GetGUID().GetCounter(); t1 = ref->GetThreat(); }
            else if (rank == 1) { t2Guid = ref->GetVictim()->GetGUID().GetCounter(); t2 = ref->GetThreat(); }
            else break;
            ++rank;
        }

        for (Player* member : ctx.bots)
        {
            if (!member || !member->IsInWorld() || member->GetMap() != ctx.boss->GetMap())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(member);
            if (!ai)
                continue;
            bool const isTank = ai->IsTank(member);
            bool const isHeal = ai->IsHeal(member);
            if (!isTank && !isHeal)
                continue;

            CombatEvent state;
            state.type = CombatEventType::State;
            state.source = member->GetGUID();
            state.target = ctx.bossGuid;
            state.value = static_cast<int32>(mgr.GetThreat(member));
            state.detail = Acore::StringFormat(
                "boss_threat:role={} victim={} n={} t1={}:{:.0f} t2={}:{:.0f} mine={:.0f} dist={:.2f} hp={}/{} alive={}",
                isTank ? "tank" : "heal",
                victim ? victim->GetGUID().GetCounter() : 0, listSize,
                t1Guid, t1, t2Guid, t2, mgr.GetThreat(member),
                member->GetDistance2d(ctx.boss), member->GetHealth(), member->GetMaxHealth(),
                member->IsAlive());
            CombatEventBus::instance().Push(state);
        }
    }

    // ---- boss 血量采样（Task 7 = BossHp 生产者）----
    uint32 hpPct = 100;
    bool const bossKnown = ctx.bossGuid && ctx.boss != nullptr;
    if (bossKnown)
    {
        hpPct = static_cast<uint32>(std::clamp<int32>(static_cast<int32>(ctx.boss->GetHealthPct()), 0, 100));
        ctx.bossHpMin = std::min<uint32>(ctx.bossHpMin, hpPct);
    }
    // the row once a second: every tick wrote one per 1-2 ms, 90% of an attempt's events (bossHpMin stays per tick)
    if (bossKnown && ctx.attemptElapsedMs - _lastBossHpSampleMs >= 1000)
    {
        _lastBossHpSampleMs = ctx.attemptElapsedMs;
        CombatEvent hp;
        hp.type = CombatEventType::BossHp;
        hp.source = ctx.bossGuid;                       // 成员过滤要求 source == boss guid
        hp.actorEntry = ctx.scenario ? ctx.scenario->GetBossEntry() : 0;
        hp.value = static_cast<int32>(hpPct);           // 0-100
        CombatEventBus::instance().Push(hp);
    }

    SampleState(ctx);

    // ---- 判定（优先级 Kill > Wipe > Timeout > Aborted）----
    // Kill 候选需「真实死亡证据」：boss 血读到 0 **且** CombatEventBus 已确认
    // boss 死亡事件（BossDeathSeen）。单凭 boss 指针消失（!bossKnown = evade/
    // reset/瞬时失效）不得判 Kill —— 指针找不到 ≠ boss 已死；击杀后 boss 尸体
    // 仍在场且血量读 0，配合 Death 事件才是确凿信号（击杀后 despawn 需守卫确认）。
    if (ctx.scenario && ctx.scenario->GetEventStarterEntry())
    {
        // Escort survival is a hard normal-rule condition and must win over any
        // transient/stale instance state. The starter is tracked as ctx.boss.
        if (!ctx.boss || !ctx.boss->IsAlive())
        {
            ctx.notes = "scripted event escort died";
            LOG_INFO("raidtest", "AttemptObserver: scripted event escort {} died", ctx.bossGuid.ToString());
            return AttemptResult::Wipe;
        }

        Map* map = ctx.bots.empty() ? nullptr : ctx.bots.front()->GetMap();
        InstanceScript* script = map && map->ToInstanceMap() ? map->ToInstanceMap()->GetInstanceScript() : nullptr;
        if (script && script->GetBossState(ctx.scenario->GetEventCompletionBossState()) == DONE)
        {
            LOG_INFO("raidtest", "AttemptObserver: scripted event completion state {} reached DONE",
                ctx.scenario->GetEventCompletionBossState());
            return AttemptResult::Kill;
        }
    }

    bool const bossDeathSeen = CombatEventBus::instance().BossDeathSeen();
    // 双 boss（KillGateSpawn）：BossEntry 死后还需第二个必死目标收到真实死亡才判
    // Kill；gate 存活期间不算击杀（uk 斯卡瓦德先死会变幽灵，须等达尔隆也死）。
    bool const gatePending = !ctx.killGateGuid.IsEmpty() &&
        !CombatEventBus::instance().DeathSeen(ctx.killGateGuid);
    bool const councilKill = ctx.scenario && ctx.scenario->HasKillOnBossState();
    bool const bossDown = hpPct == 0 && bossDeathSeen && !gatePending && !councilKill;
    if (bossDown)
    {
        if (++_killSamples >= kSampleConfirmTicks)
        {
            LOG_INFO("raidtest",
                "AttemptObserver: kill confirmed (boss {} hp=0% + boss death event, {} consecutive sample(s))",
                ctx.bossGuid.ToString(), _killSamples);
            return AttemptResult::Kill;
        }
    }
    else
        _killSamples = 0;

    if (councilKill && !ctx.bots.empty() && ctx.bots.front())
    {
        Map* stateMap = ctx.bots.front()->GetMap();
        InstanceScript* script = stateMap && stateMap->ToInstanceMap() ? stateMap->ToInstanceMap()->GetInstanceScript() :
            nullptr;
        if (script && script->GetBossState(ctx.scenario->GetKillOnBossState()) == DONE)
        {
            LOG_INFO("raidtest", "AttemptObserver: kill confirmed (boss state {} DONE)", ctx.scenario->GetKillOnBossState());
            ctx.notes = "boss state completion";
            return AttemptResult::Kill;
        }
    }

    // 以实例数据判完成（多只投降型 boss 都投降后，副本进度数据到位）。
    if (ctx.scenario && ctx.scenario->HasKillOnInstanceData() && !ctx.bots.empty() && ctx.bots.front())
    {
        Map* dataMap = ctx.bots.front()->GetMap();
        InstanceScript* script = dataMap && dataMap->ToInstanceMap() ? dataMap->ToInstanceMap()->GetInstanceScript() :
            nullptr;
        if (script && script->GetData(ctx.scenario->GetKillOnInstanceDataId()) >= ctx.scenario->GetKillOnInstanceDataValue())
        {
            LOG_INFO("raidtest", "AttemptObserver: kill confirmed (instance data {} >= {})",
                ctx.scenario->GetKillOnInstanceDataId(), ctx.scenario->GetKillOnInstanceDataValue());
            ctx.notes = "instance data completion";
            return AttemptResult::Kill;
        }
    }

    // 投降型 boss（Mal'Ganis：致命伤害置 0 → 免疫、NON_ATTACKABLE、施放奖励法术后 evade），血量永远不归零。
    if (ctx.scenario && ctx.scenario->GetKillOnBossSurrender() && ctx.boss && ctx.boss->IsAlive() &&
        ctx.bossHpMin <= 10 && ctx.boss->HasUnitFlag(UNIT_FLAG_NON_ATTACKABLE))
    {
        if (++_surrenderSamples >= kSampleConfirmTicks)
        {
            LOG_INFO("raidtest", "AttemptObserver: kill confirmed (boss {} surrendered: hp_min={}% non_attackable)",
                ctx.bossGuid.ToString(), ctx.bossHpMin);
            ctx.notes = "boss surrendered";
            return AttemptResult::Kill;
        }
    }
    else
        _surrenderSamples = 0;

    bool const allDead = std::all_of(ctx.bots.begin(), ctx.bots.end(), [](Player* bot)
    {
        return !bot || bot->isDead();
    });
    // B2-6：anyDead = 已有至少一个 bot 阵亡（战斗已实质发生）。stuck-abort 判定
    // 用它区分「战前卡壳（无人伤亡）」与「战斗中 boss 脱战（有人阵亡）」，后者不
    // 再 abort，把全灭交给 wipe 分支。与 allDead 同源，仅量词不同。
    bool const anyDead = std::any_of(ctx.bots.begin(), ctx.bots.end(), [](Player* bot)
    {
        return bot && bot->isDead();
    });
    if (allDead)
    {
        if (++_wipeSamples >= kSampleConfirmTicks)
        {
            LOG_INFO("raidtest", "AttemptObserver: wipe confirmed (all {} raid member(s) dead)",
                ctx.bots.size());
            return AttemptResult::Wipe;
        }
    }
    else
        _wipeSamples = 0;

    // 全灭后 bot 自动释放灵魂、在副本外的灵魂医者处复活：isDead() 不再成立，allDead 永远凑不齐；
    // 紫罗兰监狱的 boss 脱战后整体 despawn 重生，下面的「boss 回满血」判据也看不到他。run1166
    // 5 人 50–54 秒内全部阵亡，却空跑到 480 秒记成 timeout。本场有过死亡、且每个成员都已死亡或
    // 不在场景地图上 → 判 Wipe 并注明来源。
    uint32 const scenarioMap = ctx.scenario ? ctx.scenario->GetMapId() : 0;
    bool const allDeadOrGone = scenarioMap && std::all_of(ctx.bots.begin(), ctx.bots.end(),
        [scenarioMap](Player* bot)
        {
            return !bot || bot->isDead() || !bot->IsInWorld() || bot->GetMapId() != scenarioMap;
        });
    bool const memberDeathSeen = std::any_of(ctx.bots.begin(), ctx.bots.end(), [](Player* bot)
    {
        return bot && CombatEventBus::instance().DeathSeen(bot->GetGUID());
    });
    if (!allDead && allDeadOrGone && memberDeathSeen)
    {
        if (++_wipeGoneSamples >= kSampleConfirmTicks)
        {
            LOG_INFO("raidtest", "AttemptObserver: wipe confirmed (every member dead or no longer on map {})",
                scenarioMap);
            ctx.notes = "all members dead or left the instance";
            return AttemptResult::Wipe;
        }
    }
    else
        _wipeGoneSamples = 0;

    // 团灭窗口判据（用户口径：「5 人都死了就该判团灭，不是跑尸体」）。
    // playerbots 的 bot 死后约 2 秒就在墓地复活 ——「同一 tick 全员 isDead()」只存在
    // 一两秒，上面的 allDead 因而几乎永不成立，真团灭被让给 route stalled 一类的中止。
    // run2320：310–313s 五人相继阵亡，315s 已经 alive=1/5；队伍跑尸回来后又在原地磨了
    // 450 秒，最后以 aborted "route stalled at 84 yd" 收场。run2272 同型。
    // 改成按窗口判：全员都在本次 attempt 内死过、且首末死亡间隔 <= kWipeClusterMs。
    // 阈值实测（2026-10-06 起 315 场，取 raidtest_events 里成员（actor_entry=0）的 death
    // 事件，算「凑齐 5 个不同成员的最小时间窗」）：
    //   wipe 场：97 次全员死亡，最小同死窗口中位 31s、p25 22s、min 1s；
    //   kill 场：只有 2 次全员死过，最小同死窗口 735s / 1723s。
    // 60s 落在 [17s, 735s] 那段空档里 —— 对 65 场 kill 零误伤，同时把 3 场被记成
    // aborted 的真团灭（窗口 3s / 11s / 17s）收回成 wipe。
    if (!allDead && !ctx.bots.empty())
    {
        bool everyMemberDied = true;
        bool haveFirst = false;
        uint32 clusterFirst = 0, clusterLast = 0;
        for (Player* bot : ctx.bots)
        {
            std::optional<uint32> const died =
                bot ? CombatEventBus::instance().FirstDeathRelMs(bot->GetGUID()) : std::nullopt;
            if (!died)
            {
                everyMemberDied = false;
                break;
            }
            if (!haveFirst || *died < clusterFirst)
            {
                clusterFirst = *died;
                haveFirst = true;
            }
            if (*died > clusterLast)
                clusterLast = *died;
        }
        if (everyMemberDied && clusterLast - clusterFirst <= kWipeClusterMs)
        {
            if (++_wipeClusterSamples >= kSampleConfirmTicks)
            {
                LOG_INFO("raidtest",
                    "AttemptObserver: wipe confirmed (all {} member(s) died within {}ms window, limit {}ms)",
                    ctx.bots.size(), clusterLast - clusterFirst, kWipeClusterMs);
                ctx.notes = "all members died within a short window";
                return AttemptResult::Wipe;
            }
        }
        else
            _wipeClusterSamples = 0;
    }

    if (ctx.attemptTimeoutMs && ctx.attemptElapsedMs >= ctx.attemptTimeoutMs)
    {
        if (++_timeoutSamples >= kSampleConfirmTicks)
        {
            LOG_INFO("raidtest", "AttemptObserver: timeout confirmed (elapsed {}ms >= {}ms)",
                ctx.attemptElapsedMs, ctx.attemptTimeoutMs);
            return AttemptResult::Timeout;
        }
    }
    else
        _timeoutSamples = 0;

    // 战前/战中卡壳：boss 在场但脱离战斗、且全团存活（pull 未落地 / 战斗中 reset
    // 回满血不再接战）→ aborted（不是 wipe，避免把流程 bug 记成战斗失败）。
    // B2-6 修正：原实现用「!allDead（还有人活）」当「全团存活」，战斗已有 bot 死亡时
    // boss 脱战仍误判 aborted（run36：9 死、坦克独活 19s 后 boss 脱战，abort 抢先于
    // wipe——全灭事实被吞）。改为「!anyDead（无人死亡）」——一旦有人阵亡即视为战斗已
    // 实质发生，boss 脱战不再判 aborted，把终态让给 wipe（全员死亡）/ timeout。
    bool const bossInCombat = ctx.boss && ctx.boss->IsInCombat();
    // EngageConfirmBossState：实例状态仍是「遭遇进行中」时，boss 暂未参战属于脚本走位（哈多诺克斯爬坡），
    // 不当作卡住或复位；遭遇真的复位时状态会退回，下面两条规则随之恢复生效。
    bool encounterStateActive = false;
    if (ctx.scenario && ctx.scenario->HasEngageConfirmBossState() && !ctx.bots.empty() && ctx.bots.front())
    {
        Map* stateMap = ctx.bots.front()->GetMap();
        InstanceScript* script = stateMap && stateMap->ToInstanceMap() ?
            stateMap->ToInstanceMap()->GetInstanceScript() : nullptr;
        encounterStateActive = script &&
            uint32(script->GetBossState(ctx.scenario->GetEngageConfirmBossStateId())) ==
                ctx.scenario->GetEngageConfirmBossStateValue();
    }
    // 同上，按实例数据（不用 boss 状态的副本脚本）：Gortok 在四只小 boss 死前不可选中、未必在战斗。
    if (!encounterStateActive && ctx.scenario && ctx.scenario->HasEngageConfirmInstanceData() && !ctx.bots.empty() &&
        ctx.bots.front())
    {
        Map* stateMap = ctx.bots.front()->GetMap();
        InstanceScript* script = stateMap && stateMap->ToInstanceMap() ?
            stateMap->ToInstanceMap()->GetInstanceScript() : nullptr;
        encounterStateActive = script && ctx.scenario->EngageConfirmInstanceDataMet(
            script->GetData(ctx.scenario->GetEngageConfirmInstanceDataId()));
    }
    // KillOnBossState（议会型遭遇，天启四骑士）：BossEntry 只是开怪目标，他先死、脱战后遭遇仍在进行，
    // 实例状态 IN_PROGRESS 期间不判卡住（run 1724/1725 科尔塔兹已被击杀，被误判 boss lost combat 中止）。
    if (!encounterStateActive && ctx.scenario && ctx.scenario->HasKillOnBossState() && !ctx.bots.empty() &&
        ctx.bots.front())
    {
        Map* stateMap = ctx.bots.front()->GetMap();
        InstanceScript* script = stateMap && stateMap->ToInstanceMap() ?
            stateMap->ToInstanceMap()->GetInstanceScript() : nullptr;
        encounterStateActive = script && script->GetBossState(ctx.scenario->GetKillOnBossState()) == IN_PROGRESS;
    }
    // 双 boss：gate 未死期间 encounter 仍进行（BossEntry 可能已死变幽灵），卡壳判定
    // 挂起，终态交给 Kill（gate 死）/ Wipe / Timeout。
    if ((!ctx.scenario || !ctx.scenario->GetEventStarterEntry()) && bossKnown && !bossInCombat && !anyDead && !gatePending &&
        !encounterStateActive)
    {
        if (++_abortSamples >= kStuckAbortTicks)
        {
            // 中途复位 ≠ 卡住：boss 在本 attempt 里挨过打，现在又 evade（或已回满血）——遭遇已经重置，
            // 这是战斗失败。阿努巴拉克潜地期间队伍清完小怪全员脱战，boss 仇恨表清空后 evade
            // （run999 中止瞬间 evade=true engaged=false hp=12%），ilvl 200 档 7 次都被记成 aborted、
            // 排除在样本外。开怪没落地（从未掉血）仍判 aborted；掉过血但未 evade、未满血（如血量读 0
            // 的死亡判定竞态，run640/665）也仍判 aborted，交给人工核对。
            if (ctx.bossHpMin < 100 && (ctx.boss->IsInEvadeMode() || ctx.boss->IsFullHealth()))
            {
                LOG_WARN("raidtest", "AttemptObserver: encounter reset mid-fight without deaths (hp={}%, min={}%, "
                    "evade={}, {} consecutive sample(s)) - wipe", hpPct, ctx.bossHpMin, ctx.boss->IsInEvadeMode(),
                    _abortSamples);
                ctx.notes = "encounter reset mid-fight (no deaths)";
                return AttemptResult::Wipe;
            }
            LOG_WARN("raidtest", "AttemptObserver: boss lost combat state (hp={}%, {} consecutive sample(s)) - "
                "aborted (stuck, no deaths yet) guid={} in_combat={} engaged={} evade={} full_hp={} flags=0x{:X}",
                hpPct, _abortSamples, ctx.boss->GetGUID().ToString(), ctx.boss->IsInCombat(), ctx.boss->IsEngaged(),
                ctx.boss->IsInEvadeMode(), ctx.boss->IsFullHealth(), ctx.boss->GetUnitFlags());
            ctx.notes = "boss lost combat state (stuck/reset)";
            return AttemptResult::Aborted;
        }
    }
    else
        _abortSamples = 0;

    // 「已经打输了但还没死光」：有人阵亡、boss 脱战并回满血、残存者也脱战 —— 这一局已经结束，
    // 再等下去只是空跑到超时。原实现只有 allDead -> Wipe 与 !anyDead -> Aborted 两条路径，
    // 萨满自复活独活这类情形两条都不占：run 512/515/520 共 5 次 timeout，每次白跑约 200 秒。
    // 判成 Wipe（确实没击杀），notes 注明来源，与真正跑满时限的 timeout 区分开。
    bool const bossReset = bossKnown && !bossInCombat && ctx.boss->IsFullHealth();
    bool const raidOutOfCombat = std::none_of(ctx.bots.begin(), ctx.bots.end(), [](Player* bot)
    {
        return bot && bot->IsAlive() && bot->IsInCombat();
    });
    if ((!ctx.scenario || !ctx.scenario->GetEventStarterEntry()) && anyDead && bossReset && raidOutOfCombat && !gatePending &&
        !encounterStateActive)
    {
        if (++_encounterResetSamples >= kStuckAbortTicks)
        {
            LOG_INFO("raidtest", "AttemptObserver: encounter reset after partial wipe "
                "(boss back to full hp and out of combat, {} consecutive sample(s)) - ending attempt early",
                _encounterResetSamples);
            ctx.notes = "encounter reset after partial wipe";
            return AttemptResult::Wipe;
        }
    }
    else
        _encounterResetSamples = 0;

    // 脚本事件的同类情形：护送者（ctx.boss）本身不进战斗、不掉血，上面的 bossReset 永远不成立。
    // 事件失败后不再刷怪，而萨满复生/法师独活会让 allDead 不成立，run806/807 各空等到 900 秒。
    // 有人阵亡、事件未完成（DONE 已在前面判 Kill）、残存者连续 45 秒脱战 → 判 Wipe 并注明来源。
    if (ctx.scenario && ctx.scenario->GetEventStarterEntry() && anyDead && raidOutOfCombat)
    {
        if (!_scriptedStallSinceMs)
            _scriptedStallSinceMs = std::max<uint32>(ctx.attemptElapsedMs, 1);
        else if (ctx.attemptElapsedMs - _scriptedStallSinceMs >= kScriptedEventStallMs)
        {
            LOG_INFO("raidtest", "AttemptObserver: scripted event stalled after casualties "
                "(survivors out of combat for {}ms) - ending attempt early",
                ctx.attemptElapsedMs - _scriptedStallSinceMs);
            ctx.notes = "scripted event stalled after casualties";
            return AttemptResult::Wipe;
        }
    }
    else
        _scriptedStallSinceMs = 0;

    return AttemptResult::Ongoing;
}
